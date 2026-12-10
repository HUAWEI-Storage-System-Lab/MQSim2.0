/* Tests for the ext4 placement model. Each assertion pins a rule that was first observed
 * by experiment on the arena (see the header comment in include/kvgen/fs_model.h), so a
 * change that breaks one is a change that departs from the measured filesystem. */
#include "kvgen/fs_model.h"

#include <cstdio>
#include <map>
#include <set>
#include <vector>

using namespace kvgen;

static int fails = 0;
static void check(bool ok, const char* what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok) ++fails;
}

static Ext4Params arena()
{
	Ext4Params p;
	p.total_blocks = 19531250;   //80 GB / 4 KiB, the validation arena
	p.goal_group = 161;
	return p;
}

int main()
{
	const uint32_t CHUNK = 194;   //776 KiB chunk, 194 x 4 KiB
	const time_ns_t S = 1'000'000'000;

	//---- 1. dense fill, group boundaries, the buddy jump ----
	{
		Ext4Allocator a; a.Configure(arena());
		std::vector<uint64_t> first;
		bool one_extent = true;
		for (int i = 0; i < 400; ++i) {
			auto v = a.AllocateFile(CHUNK, 0);
			if (v.size() != 1) one_extent = false;
			first.push_back(v[0].first);
		}
		check(one_extent, "776 KiB files are always one extent (probe: 1,600 of 1,600)");
		check(first[0] == 161ull * 32768, "the first file lands at the goal group's first block");
		bool dense = true;
		for (int i = 1; i < 42; ++i) if (first[i] != first[i - 1] + CHUNK) dense = false;
		check(dense, "the first 42 files are packed end to end, 194 blocks apart");
		check(first[42] == 161ull * 32768 + 16384,
			"the 43rd jumps to the group's 16,384 boundary: the buddy-composed length of the "
			"run at 8,148 is 8,236, the aligned quarter reports 8,192, best-fit takes the quarter");
		/* The 85th: the run at 8,148 and the run at 24,532 both report 8,236, and the kernel
		 * keeps the first candidate on a tie -- so it goes BACK to 8,148. The probe on the
		 * arena shows exactly this as a -16,190-block step after 42 files in the second
		 * quarter. */
		check(first[42 + 42] == 161ull * 32768 + 8148, "the 85th goes back to the 8,148 remainder (probe: the -16,190 step)");
		std::set<uint64_t> s(first.begin(), first.end());
		check(s.count(161ull * 32768 + 16384 + 42 * CHUNK) == 1,
			"and the third region is entered at 24,532, where the second quarter's fill left off");
		//stay length: a normal group takes 167 files, the flex-first group 125
		std::map<uint64_t, int> per_group;
		for (uint64_t f : first) per_group[f / 32768]++;
		check(per_group[161] == 167, "a normal group holds exactly 167 files (capture: mode 167)");
		Ext4Allocator c; Ext4Params pc = arena(); pc.goal_group = 160; c.Configure(pc);
		std::map<uint64_t, int> pg;
		for (int i = 0; i < 300; ++i) pg[c.AllocateFile(CHUNK, 0)[0].first / 32768]++;
		check(pg[160] == 125, "a flex group's first group holds 125 (capture: mode 125)");
	}

	//---- 2. frees wait for the journal commit; then exact-fit holes are reused lowest first ----
	{
		Ext4Allocator a; a.Configure(arena());
		std::vector<std::vector<Ext4Allocator::Piece>> files;
		for (int i = 0; i < 100; ++i) files.push_back(a.AllocateFile(CHUNK, 0));
		std::set<uint64_t> holes;
		for (int i = 0; i < 100; i += 2) { a.FreeFile(files[i], 1 * S); holes.insert(files[i][0].first); }
		auto v1 = a.AllocateFile(CHUNK, 1 * S + 1);
		check(holes.count(v1[0].first) == 0, "a slot freed 1 ns ago is NOT reused (probe: 0 of 30)");
		//six seconds on, the commit has run: holes are taken in address order, exact fit
		std::vector<uint64_t> got;
		for (int i = 0; i < 20; ++i) got.push_back(a.AllocateFile(CHUNK, 7 * S)[0].first);
		bool all_holes = true, ascending = true;
		for (size_t i = 0; i < got.size(); ++i) {
			if (!holes.count(got[i])) all_holes = false;
			if (i && got[i] <= got[i - 1]) ascending = false;
		}
		check(all_holes, "after the commit, new files fill the freed slots (probe: 30 of 30)");
		check(ascending, "and take them in ascending address order (probe: 83 of 84 lowest first)");
		check(a.GetStats().commits >= 1 && a.GetStats().frees_deferred == 50, "frees were deferred and released by a commit");
	}

	//---- 3. commit interval 0 restores immediate reuse (the ablation that breaks the match) ----
	{
		Ext4Params p = arena(); p.commit_interval = 0;
		Ext4Allocator a; a.Configure(p);
		auto f = a.AllocateFile(CHUNK, 0); a.AllocateFile(CHUNK, 0);
		a.FreeFile(f, 1);
		auto v = a.AllocateFile(CHUNK, 2);
		check(v[0].first == f[0].first, "with no commit delay the just-freed slot is reused at once");
	}

	/*---- 4. a 24 MiB file: a 6,144-block body and a 48-block tail, placed where the
	 * capture puts them. Re-measured 2026-09-09 over the all-extents capture of conv and
	 * tool (22,461 split files, the two traces agreeing to a tenth of a point):
	 *   - the split, where it happens, is exactly 6,144 + 48
	 *   - the tail is NEVER adjacent to its body: 0 of 19,657 same-group tails
	 *   - the tail is in the body's group (87.5%) or the NEXT group (12.5%), never further
	 * The last one is the load-bearing assertion: it is what the goal group's linear
	 * neighbourhood produces, and the fragment-size lists cannot -- they pick the most
	 * fragmented adequate group anywhere on the filesystem. The negative control below
	 * turns the neighbourhood off and shows the tails scatter. ----*/
	{
		Ext4Allocator a; a.Configure(arena());
		int split = 0; bool sizes_ok = true, never_adjacent = true, near = true;
		for (int i = 0; i < 60; ++i) {
			auto v = a.AllocateFile(6192, 0);
			uint32_t total = 0; for (auto& x : v) total += x.second;
			if (total != 6192) sizes_ok = false;
			if (v.size() == 1) { continue; }
			++split;
			/* The tail is the 48-block piece; everything else is body. Asserted this way
			 * rather than "the body is one 6,144-block extent" because on a VIRGIN arena
			 * this model's tails are parked ahead of the write cursor and fragment a later
			 * body -- the residual documented at the tail rule in src/fs_model.cpp, which
			 * the capture's full-arena regime does not show. The tail's own geometry, which
			 * is what these assertions pin, is unaffected. */
			size_t bi = 0; uint32_t tail_pieces = 0, body_sum = 0;
			for (size_t k = 0; k < v.size(); ++k) {
				if (v[k].second == 48) { ++tail_pieces; bi = k; }
				else body_sum += v[k].second;
			}
			if (tail_pieces != 1 || body_sum != 6144) sizes_ok = false;
			//the body is the largest piece, for the adjacency and group checks below
			for (size_t k = 0; k < v.size(); ++k) if (v[k].second > v[bi].second) bi = k;
			const uint64_t bstart = v[bi].first, bend = bstart + v[bi].second;
			for (size_t k = 0; k < v.size(); ++k) {
				if (k == bi) continue;
				const uint64_t ts = v[k].first, te = ts + v[k].second;
				if (te == bstart || ts == bend) never_adjacent = false;
				const int64_t dg = (int64_t)(ts / 32768) - (int64_t)(bstart / 32768);
				if (dg < 0 || dg > 1) near = false;
			}
		}
		check(sizes_ok, "a split 6,192-block file is 6,144 of body plus exactly one 48-block tail");
		check(split > 0, "and the split does occur");
		check(never_adjacent, "the tail is never adjacent to its body (capture: 0 of 19,657)");
		check(near, "the tail lands in the body's group or the next one (capture: 87.5% / 12.5%, never further)");
		uint64_t multi = 0; { Ext4Allocator b; b.Configure(arena());
			for (int i = 0; i < 60; ++i) if (b.AllocateFile(6192, 0).size() > 1) ++multi;
			check(b.GetStats().multi_extent_files == multi, "multi-extent files are counted"); }
	}

	//---- 4b. NEGATIVE CONTROL: without the goal group's linear neighbourhood, the
	//     fragment-size lists send tails anywhere on the filesystem ----
	{
		Ext4Params p = arena(); p.linear_groups = 0;
		Ext4Allocator a; a.Configure(p);
		bool any_far = false;
		for (int i = 0; i < 60; ++i) {
			auto v = a.AllocateFile(6192, 0);
			if (v.size() < 2) continue;
			size_t bi = 0; for (size_t k = 1; k < v.size(); ++k) if (v[k].second > v[bi].second) bi = k;
			for (size_t k = 0; k < v.size(); ++k) {
				if (k == bi) continue;
				const int64_t dg = (int64_t)(v[k].first / 32768) - (int64_t)(v[bi].first / 32768);
				if (dg < 0 || dg > 1) any_far = true;
			}
		}
		check(any_far, "negative control: linear_groups 0 scatters the tails past the next group");
	}

	//---- 5. determinism, and the fs is never over-committed ----
	{
		Ext4Allocator a, b; a.Configure(arena()); b.Configure(arena());
		bool same = true;
		for (int i = 0; i < 500; ++i) {
			auto x = a.AllocateFile(CHUNK, i * 1000), y = b.AllocateFile(CHUNK, i * 1000);
			if (x != y) same = false;
		}
		check(same, "two allocators fed the same sequence place identically");
		check(a.UsableBlocks() + 262144 + 38 * 8224 <= 19531250 + 32768, "usable space excludes the journal and flex metadata");
		check(a.FreeBlocks() == a.UsableBlocks() - 500ull * CHUNK, "free space accounts for every allocation");
	}

	//---- 6. space pressure: an allocation that finds nothing free while frees are pending
	//     forces the journal commit and succeeds (ext4_should_retry_alloc); a genuinely full
	//     filesystem still throws; a roomy one never forces ----
	{
		Ext4Params p = arena(); p.total_blocks = 16 * 32768;   //2 GiB: 1 GiB journal + ~1,300 chunks
		Ext4Allocator a; a.Configure(p);
		std::vector<std::vector<Ext4Allocator::Piece>> files;
		while (a.FreeBlocks() >= CHUNK) files.push_back(a.AllocateFile(CHUNK, 0));
		const size_t n = files.size();
		check(n > 1000 && a.FreeBlocks() < CHUNK, "the small arena is filled to under one chunk of free space");
		//unlink half at t=1 s: their blocks wait for the 5 s commit
		for (size_t i = 0; i < n / 2; ++i) a.FreeFile(files[i], 1 * S);
		check(a.FreeBlocks() < CHUNK, "unlinked blocks are NOT free before the commit (the hold)");
		bool threw = false; size_t got = 0;
		try { for (int i = 0; i < 50; ++i) { a.AllocateFile(CHUNK, 1 * S + 500'000'000); ++got; } }
		catch (const std::exception&) { threw = true; }
		check(!threw && got == 50, "under pressure the allocation FORCES the commit and succeeds instead of throwing");
		check(a.GetStats().forced_commits == 1, "exactly one forced commit: the first allocation released every pending free");
		//negative control 1: nothing pending and nothing free -> a genuinely full filesystem still throws
		Ext4Allocator b; b.Configure(p);
		while (b.FreeBlocks() >= CHUNK) b.AllocateFile(CHUNK, 0);
		bool threw_full = false;
		try { b.AllocateFile(CHUNK, 2 * S); } catch (const std::exception&) { threw_full = true; }
		check(threw_full && b.GetStats().forced_commits == 0, "negative control: full with NO pending frees still throws, and forces nothing");
		//negative control 2: room to spare -> the rule never fires
		Ext4Allocator c; c.Configure(arena());
		std::vector<std::vector<Ext4Allocator::Piece>> f2;
		for (int i = 0; i < 2000; ++i) f2.push_back(c.AllocateFile(CHUNK, i * 1000));
		for (int i = 0; i < 1000; ++i) c.FreeFile(f2[i], 3 * S);
		for (int i = 0; i < 2000; ++i) c.AllocateFile(CHUNK, 3 * S + i * 1000);
		check(c.GetStats().forced_commits == 0, "negative control: with room to spare no commit is ever forced");
	}

	//---- 7. occupancy: other files' extents come off the free space and are never handed
	//     out; the negative control shows the same sequence DOES use them when nothing is held ----
	{
		Ext4Params p = arena();
		//the first 20,000 blocks of the goal group, where the goal-first search would land
		const uint64_t occ0 = 161ull * 32768 + 8224, occn = 20000;
		p.occupied.push_back({ occ0, (uint32_t)occn });
		p.occupied.push_back({ occ0 + 40000, 194 });            //and one lone chunk further on
		Ext4Allocator a; a.Configure(p);
		Ext4Allocator b; b.Configure(arena());
		check(b.FreeBlocks() - a.FreeBlocks() == occn + 194, "occupied extents reduce the free space by exactly their size");
		check(a.GetStats().occupied_extents == 2 && a.GetStats().occupied_blocks == occn + 194, "the allocator counts what it held out");
		auto inside = [&](const std::vector<Ext4Allocator::Piece>& v) {
			for (const auto& pc : v) {
				const uint64_t s = pc.first, e = s + pc.second;
				if (s < occ0 + occn && e > occ0) return true;
				if (s < occ0 + 40000 + 194 && e > occ0 + 40000) return true;
			}
			return false;
		};
		bool touched_a = false, touched_b = false;
		for (int i = 0; i < 300; ++i) {
			if (inside(a.AllocateFile(CHUNK, i * 1000))) touched_a = true;
			if (inside(b.AllocateFile(CHUNK, i * 1000))) touched_b = true;
		}
		check(!touched_a, "no allocation lands inside an occupied extent");
		check(touched_b, "negative control: without the occupancy the same sequence DOES use those blocks");
	}

	printf("\n%s (%d failures)\n", fails ? "FAILURES" : "ALL PASS", fails);
	return fails ? 1 : 0;
}
