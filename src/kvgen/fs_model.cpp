#include "kvgen/fs_model.h"

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <vector>

namespace kvgen
{
	void Ext4Allocator::Configure(const Ext4Params& p)
	{
		if (p.total_blocks == 0 || p.group_blocks == 0) {
			throw std::runtime_error("Ext4Allocator: total_blocks and group_blocks must be non-zero");
		}
		p_ = p;
		ngroups_ = (uint32_t)((p.total_blocks + p.group_blocks - 1) / p.group_blocks);
		groups_.assign(ngroups_, Group{});
		for (auto& l : lists_) l.clear();
		pending_.clear();
		last_commit_ = INT64_MIN;
		stream_valid_ = false;
		last_group_ = -1;
		stats_ = Stats{};
		usable_ = 0;

		/* mke2fs puts the journal in the middle of the device; it occupies whole groups
		 * that no file can use. Which groups exactly does not matter for placement
		 * statistics -- it matters that ~1 GiB of groups is not there. */
		const uint32_t jgroups = (uint32_t)((p.journal_blocks + p.group_blocks - 1) / p.group_blocks);
		const uint32_t jstart = ngroups_ / 2;
		for (uint32_t g = 0; g < ngroups_; ++g) {
			uint64_t lo = (uint64_t)g * p.group_blocks;
			uint64_t hi = std::min<uint64_t>(lo + p.group_blocks, p.total_blocks);
			if (p.flex_size && g % p.flex_size == 0) lo += p.flex_meta_blocks;
			if (g >= jstart && g < jstart + jgroups) continue;
			if (hi <= lo) continue;
			groups_[g].runs[lo] = (uint32_t)(hi - lo);
			groups_[g].free = hi - lo;
			usable_ += hi - lo;
		}
		/* Other files' extents come off the free space before any list is built, so every
		 * group's order reflects the space the workload could actually use. */
		for (const auto& e : p.occupied) {
			occupy(e.first, e.second);
			stats_.occupied_extents++;
		}
		/* The kernel fills its lists as it first loads each group's buddy, from the goal
		 * group onward. The replica showed the placement metric is insensitive to this
		 * order (asc / desc / two shuffles gave p90 14 / 14 / 14 / 14 on coder). */
		for (uint32_t k = 0; k < ngroups_; ++k) {
			reorder((p.goal_group + k) % ngroups_);
		}
	}

	uint64_t Ext4Allocator::FreeBlocks() const
	{
		uint64_t f = 0;
		for (const auto& g : groups_) f += g.free;
		return f;
	}

	int Ext4Allocator::fragOrder(uint64_t avg)
	{
		//mb_avg_fragment_size_order: fls(len) - 2, clamped to the list range
		int fls = 0;
		while (avg) { ++fls; avg >>= 1; }
		int o = fls - 2;
		if (o < 0) o = 0;
		if (o > 13) o = 13;
		return o;
	}

	void Ext4Allocator::reorder(uint32_t g)
	{
		Group& gr = groups_[g];
		const int o = gr.runs.empty() ? -1 : fragOrder(gr.free / gr.runs.size());
		if (o == gr.order) return;
		if (gr.order >= 0) lists_[gr.order].erase(gr.where);
		gr.order = o;
		if (o >= 0) {
			lists_[o].push_back(g);
			gr.where = std::prev(lists_[o].end());
		}
	}

	bool Ext4Allocator::good(uint32_t g, uint32_t need) const
	{
		//ext4_mb_good_group at CR_GOAL_LEN_FAST: average free fragment >= request
		const Group& gr = groups_[g];
		return !gr.runs.empty() && gr.free / gr.runs.size() >= need;
	}

	uint32_t Ext4Allocator::composed(uint64_t start, uint64_t run_end, uint32_t need) const
	{
		/* mb_find_extent: from `start`, add the largest aligned free buddy that fits in the
		 * run, until the sum reaches `need` or the run ends. The sum is what the scan
		 * compares -- not the run's true length. */
		uint64_t len = 0, i = start;
		while (len < need && i < run_end) {
			uint32_t o = 0;
			while (o < p_.max_order && (i % (1ull << (o + 1))) == 0 && i + (1ull << (o + 1)) <= run_end) ++o;
			len += 1ull << o;
			i += 1ull << o;
		}
		return (uint32_t)len;
	}

	bool Ext4Allocator::scan(uint32_t g, uint32_t need, uint64_t& start,
		std::map<uint64_t, uint32_t>::iterator& run, uint64_t skip_run)
	{
		/* ext4_mb_complex_scan_group under a cheap criterion: walk free runs in address
		 * order, skip runs shorter than the request, measure buddy-composed candidates.
		 * Exact fit returns at once; otherwise the smallest adequate candidate is used
		 * once more than mb_min_to_scan candidates have been seen, and the scan gives up
		 * after mb_max_to_scan. */
		Group& gr = groups_[g];
		bool have_best = false;
		uint64_t best_start = 0; uint32_t best_len = 0;
		std::map<uint64_t, uint32_t>::iterator best_run;
		uint32_t found = 0;
		for (auto it = gr.runs.begin(); it != gr.runs.end(); ++it) {
			if (it->second < need) continue;
			if (it->first == skip_run) continue;
			uint64_t i = it->first;
			const uint64_t end = it->first + it->second;
			while (end - i >= need) {
				const uint32_t L = composed(i, end, need);
				++found;
				if (L == need) { start = i; run = it; return true; }
				if (L > need && (!have_best || L < best_len)) {
					have_best = true; best_start = i; best_len = L; best_run = it;
				}
				if (found > p_.mb_max_to_scan) goto done;
				if (have_best && found > p_.mb_min_to_scan) goto done;
				i += L;
			}
		}
	done:
		if (!have_best) return false;
		start = best_start; run = best_run;
		return true;
	}

	uint64_t Ext4Allocator::take(uint32_t g, std::map<uint64_t, uint32_t>::iterator run,
		uint64_t start, uint32_t len)
	{
		Group& gr = groups_[g];
		const uint64_t rs = run->first;
		const uint32_t rl = run->second;
		gr.runs.erase(run);
		if (start > rs) gr.runs[rs] = (uint32_t)(start - rs);
		const uint64_t tail = rs + rl - (start + len);
		if (tail > 0) gr.runs[start + len] = (uint32_t)tail;
		gr.free -= len;
		reorder(g);
		stats_.pieces++;
		return start;
	}

	uint32_t Ext4Allocator::hold(uint32_t g, uint64_t start, uint32_t len)
	{
		/* Take up to `len` blocks at `start` out of the free space, with no statistics:
		 * the caller is standing in for an allocation writeback has already made but this
		 * model has not reached yet, and gives them back with freeNow(). */
		Group& gr = groups_[g];
		auto it = gr.runs.find(start);
		if (it == gr.runs.end()) return 0;
		const uint32_t take_len = std::min(it->second, len);
		const uint32_t rest = it->second - take_len;
		gr.runs.erase(it);
		if (rest) gr.runs[start + take_len] = rest;
		gr.free -= take_len;
		reorder(g);
		return take_len;
	}

	void Ext4Allocator::occupy(uint64_t start, uint32_t len)
	{
		const uint64_t end = start + len;
		while (start < end) {
			const uint32_t g = (uint32_t)(start / p_.group_blocks);
			if (g >= ngroups_) break;
			const uint64_t gend = std::min<uint64_t>((uint64_t)(g + 1) * p_.group_blocks, end);
			Group& gr = groups_[g];
			//every free run overlapping [start, gend), collected first: the carve edits the map
			std::vector<std::pair<uint64_t, uint32_t>> hits;
			auto it = gr.runs.upper_bound(start);
			if (it != gr.runs.begin()) --it;
			for (; it != gr.runs.end() && it->first < gend; ++it) {
				if (it->first + it->second > start) hits.push_back(*it);
			}
			for (const auto& h : hits) {
				const uint64_t rs = h.first, re = rs + h.second;
				const uint64_t lo = std::max(rs, start), hi = std::min(re, gend);
				if (lo >= hi) continue;
				gr.runs.erase(rs);
				if (lo > rs) gr.runs[rs] = (uint32_t)(lo - rs);
				if (re > hi) gr.runs[hi] = (uint32_t)(re - hi);
				gr.free -= hi - lo;
				usable_ -= hi - lo;
				stats_.occupied_blocks += hi - lo;
			}
			start = gend;
		}
	}

	void Ext4Allocator::forceCommit()
	{
		for (const Pending& f : pending_) freeNow(f.start, f.len);
		pending_.clear();
		stats_.forced_commits++;
		stats_.commits++;
		if (now_ != INT64_MIN) last_commit_ = now_;   //a new transaction starts now
	}

	void Ext4Allocator::commit(time_ns_t now)
	{
		if (p_.commit_interval <= 0) {
			for (const Pending& f : pending_) freeNow(f.start, f.len);
			pending_.clear();
			return;
		}
		if (last_commit_ == INT64_MIN) last_commit_ = now;
		while (now - last_commit_ >= p_.commit_interval) {
			last_commit_ += p_.commit_interval;
			stats_.commits++;
			std::vector<Pending> keep;
			for (const Pending& f : pending_) {
				if (f.t < last_commit_) freeNow(f.start, f.len);
				else keep.push_back(f);
			}
			pending_.swap(keep);
		}
	}

	void Ext4Allocator::freeNow(uint64_t start, uint32_t len)
	{
		const uint32_t g = (uint32_t)(start / p_.group_blocks);
		Group& gr = groups_[g];
		uint64_t s = start; uint64_t l = len;
		//merge with the run ending at s
		auto next = gr.runs.lower_bound(s);
		if (next != gr.runs.begin()) {
			auto prev = std::prev(next);
			if (prev->first + prev->second == s) { s = prev->first; l += prev->second; gr.runs.erase(prev); }
		}
		//merge with the run starting at s + l
		next = gr.runs.find(start + len);
		if (next != gr.runs.end()) { l += next->second; gr.runs.erase(next); }
		gr.runs[s] = (uint32_t)l;
		gr.free += len;
		reorder(g);
	}

	bool Ext4Allocator::allocAtGoal(uint64_t goal_block, uint32_t need, Piece& out)
	{
		/* ext4_mb_find_by_goal for a stream piece: the request fits exactly at the goal
		 * block if the free run holding that block extends at least `need` beyond it. */
		if (goal_block >= p_.total_blocks) return false;
		const uint32_t g = (uint32_t)(goal_block / p_.group_blocks);
		Group& gr = groups_[g];
		auto it = gr.runs.upper_bound(goal_block);
		if (it == gr.runs.begin()) return false;
		--it;
		if (it->first > goal_block || it->first + it->second < goal_block + need) return false;
		out = { take(g, it, goal_block, need), need };
		return true;
	}

	std::vector<Ext4Allocator::Piece> Ext4Allocator::allocRegular(uint32_t need, uint32_t goal_group)
	{
		std::vector<bool> tried(ngroups_, false);
		//1. the goal group, always first
		uint32_t g = goal_group % ngroups_;
		/* ...then p_.linear_groups groups LINEARLY after it, and only then the
		 * fragment-size lists (ext4_mb_choose_next_group's ac_groups_linear_remaining).
		 * The linear phase is what keeps a small allocation near its goal: without it the
		 * lists send every 48-block tail to the most fragmented group on the filesystem,
		 * 9.2% staying in the body's group against the capture's 87.5% (Ext4Params). */
		uint32_t linear_left = p_.linear_groups;
		for (uint32_t iter = 0; iter < ngroups_; ++iter) {
			if (!tried[g] && good(g, need)) {
				uint64_t start; std::map<uint64_t, uint32_t>::iterator run;
				if (scan(g, need, start, run)) {
					if (iter == 0) stats_.goal_hits++;
					else if (linear_left) stats_.near_hits++;
					else stats_.list_hits++;
					return { { take(g, run, start, need), need } };
				}
			}
			tried[g] = true;
			bool picked = false;
			if (linear_left) {
				--linear_left;
				g = (g + 1) % ngroups_;
				picked = true;
			} else {
				//2. CR_GOAL_LEN_FAST: the first good, untried group in the smallest adequate list
				for (int o = fragOrder(need); o <= 13 && !picked; ++o) {
					for (uint32_t cand : lists_[o]) {
						if (!tried[cand] && good(cand, need)) { g = cand; picked = true; break; }
					}
				}
			}
			if (!picked) break;
		}
		//3. CR_GOAL_LEN_SLOW: linear from the goal, any group with a run that fits
		for (uint32_t k = 0; k < ngroups_; ++k) {
			g = (goal_group + k) % ngroups_;
			uint64_t start; std::map<uint64_t, uint32_t>::iterator run;
			if (!groups_[g].runs.empty() && scan(g, need, start, run)) {
				stats_.slow_hits++;
				return { { take(g, run, start, need), need } };
			}
		}
		//4. CR_ANY_FREE: the largest pieces available, the file becomes multi-extent
		std::vector<Piece> pieces;
		uint32_t left = need;
		while (left > 0) {
			uint32_t bg = 0; std::map<uint64_t, uint32_t>::iterator best; uint32_t best_len = 0;
			for (uint32_t gg = 0; gg < ngroups_; ++gg) {
				for (auto it = groups_[gg].runs.begin(); it != groups_[gg].runs.end(); ++it) {
					if (it->second > best_len) { best_len = it->second; best = it; bg = gg; }
				}
			}
			if (best_len == 0) {
				/* Nothing free, but frees may be waiting for the periodic commit. ext4 does not
				 * fail here: ext4_should_retry_alloc forces the journal commit and the allocation
				 * is retried from the goal. Give back what this attempt already took (it was never
				 * written), release the pending frees, retry ONCE -- pending_ is empty after the
				 * forced commit, so a second failure is a genuinely full filesystem. */
				if (!pending_.empty()) {
					for (const Piece& pc : pieces) freeNow(pc.first, pc.second);
					stats_.any_free_pieces -= pieces.size();
					forceCommit();
					return allocRegular(need, goal_group);
				}
				throw std::runtime_error("Ext4Allocator: filesystem full");
			}
			const uint32_t t = std::min(best_len, left);
			pieces.push_back({ take(bg, best, best->first, t), t });
			stats_.any_free_pieces++;
			left -= t;
		}
		return pieces;
	}

	std::vector<Ext4Allocator::Piece> Ext4Allocator::AllocateFile(uint32_t blocks, time_ns_t now)
	{
		commit(now);
		now_ = now;
		stats_.files++;
		std::vector<Piece> out;
		if (blocks <= p_.writeback_piece_blocks) {
			//a closed file mapped in one go: NOPREALLOC, exact size, regular path
			out = allocRegular(blocks);
		} else {
			/* Mapped in pieces of writeback_piece_blocks. Every piece that is not the
			 * file's end is a stream allocation whose goal is the end of the previous
			 * stream allocation (s_mb_last_group/start); the final piece is allocated as a
			 * small file is. Consecutive pieces of one file coalesce when the stream goal
			 * is free, which is what makes 6,192 blocks land as 6,144 + 48. */
			uint32_t left = blocks;
			while (left > p_.writeback_piece_blocks) {
				const uint32_t piece = p_.writeback_piece_blocks;
				Piece got;
				if (stream_valid_ && allocAtGoal(stream_cursor_, piece, got)) {
					stats_.stream_goal_hits++;
				} else {
					auto v = allocRegular(piece);
					got = v.front();
					for (size_t i = 1; i < v.size(); ++i) out.push_back(v[i]);
				}
				stream_cursor_ = got.first + got.second; stream_valid_ = true;
				out.push_back(got);
				left -= piece;
			}
			/* THE TAIL, from the 2026-09-08 evening probe and re-measured on 2026-09-09
			 * over the all-extents capture -- 22,461 split 24 MiB files across conv and
			 * tool, the two traces agreeing to a tenth of a point:
			 *
			 *   - where a file splits it is exactly 6,144 + 48. 79% split, 20% are one
			 *     extent, 0.5% otherwise. The 20% is writeback mapping the whole file in
			 *     one round, a FREQUENCY this model still does not reproduce.
			 *   - the tail is NEVER adjacent to its body: 0 of 19,657 same-group tails.
			 *   - it is in the body's group 87.5% of the time and in the NEXT group 12.5%,
			 *     never anywhere else. Same-group tails sit BELOW the body (p50 8,096
			 *     blocks below its start) at the group's floor in multiples of 48, packed
			 *     with other tails; the +1 group ones sit p50 6,336 blocks past the body's
			 *     end -- one body plus a few tails, i.e. just past the NEXT file.
			 *
			 * All three follow from one fact: writeback maps the next file's body BEFORE
			 * this file's tail, so when the tail is allocated its goal block is gone and so
			 * is the space that body took. This model allocates a file in one go, so it
			 * HOLDS that space out of the tail's search instead -- one body's worth,
			 * because a cache directory's chunk files are all one size -- and gives it back
			 * immediately, so the next body still takes it through the stream goal. The
			 * tail then goes through the ordinary small-request path with its goal group set
			 * to its BODY's group, which is where its goal block lies.
			 *
			 * Measured with the hold: 90.8% of conv's tails and 91.0% of tool's land in the
			 * body's own group against the capture's 87.5%; without it 4.6%, and with the
			 * 7d8933a code (which rejected a candidate at the goal and then searched from
			 * the WRITE CURSOR's goal group) 25.1%. On the project's own placement metric
			 * tool goes from 2 / 2 / 4 to 4 / 7 / 10 against the reference's 4 / 7 / 9, and
			 * conv's max from 27 to 18 against 22.
			 *
			 * KNOWN RESIDUAL, and it is the bodies, not the tails: a tail parked ahead of
			 * the write cursor is in the way of a body this model has not allocated yet, so
			 * 24% of conv's chunks come out as three extents against the capture's 0.5%.
			 * The reference does not have that problem because its bodies are not marching
			 * -- measured the same day, its body offsets inside a group are uniform (p25
			 * 8,192, p50 14,336, p75 20,480 of 32,768), only 53.6% of bodies follow the
			 * previous one contiguously and 17.1% go BACKWARDS into freed space, where this
			 * model's stream cursor only ever moves forward. Do not quote a per-chunk
			 * extent count from this model as validated; the restore-extent figures are
			 * what the capture scores. */
			const uint64_t body_start = out.front().first;
			const uint64_t body_end = out.back().first + out.back().second;
			const uint32_t bg = (uint32_t)((body_end - 1) / p_.group_blocks);
			stats_.tails++;
			const uint32_t held = hold(bg, body_end, blocks - left);
			/* The capture's dominant case: the lowest hole in the body's group lying
			 * entirely below the body -- the small-request path packing tails at the floor. */
			std::vector<Piece> tail;
			for (auto it = groups_[bg].runs.begin(); it != groups_[bg].runs.end(); ++it) {
				if (it->first + it->second > body_start) break;      //runs are in address order
				if (it->second < left) continue;
				tail.push_back({ take(bg, it, it->first, left), left });
				stats_.tail_below_body++;
				break;
			}
			if (tail.empty()) tail = allocRegular(left, bg);
			if (held) freeNow(body_end, held);
			stats_.tail_pieces += tail.size();
			if ((uint32_t)(tail.front().first / p_.group_blocks) == bg) stats_.tail_same_group++;
			if (tail.front().first + tail.front().second == out.back().first
				|| tail.front().first == body_end) stats_.tail_unsplit++;
			out.insert(out.end(), tail.begin(), tail.end());
		}
		//coalesce adjacent pieces so the extent count reflects what the device sees
		std::sort(out.begin(), out.end());
		std::vector<Piece> merged;
		for (const Piece& pc : out) {
			if (!merged.empty() && merged.back().first + merged.back().second == pc.first) merged.back().second += pc.second;
			else merged.push_back(pc);
		}
		if (merged.size() > 1) stats_.multi_extent_files++;
		//a "stay" is consecutive FILES whose first extent shares a group
		const int64_t g = (int64_t)(merged.front().first / p_.group_blocks);
		if (last_group_ != g) { if (last_group_ >= 0) stats_.group_changes++; last_group_ = g; }
		return merged;
	}

	void Ext4Allocator::FreeFile(const std::vector<Piece>& pieces, time_ns_t now)
	{
		for (const Piece& pc : pieces) {
			pending_.push_back({ now, pc.first, pc.second });
			stats_.frees_deferred++;
		}
	}
}
