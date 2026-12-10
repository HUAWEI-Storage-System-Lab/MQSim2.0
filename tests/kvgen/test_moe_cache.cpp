/* The expert cache, gated against the reuse curve.
 *
 * The central assertion here is not a comparison, it is a THEOREM: under LRU with admission
 * at the demand and no prefetch, the cache's hit count must equal ReuseCurve::HitsAt() as an
 * integer, at every capacity, on every trace. So a defect in the cache fails here rather than
 * showing up later as a disagreement with a serving stack.
 *
 * Everything else in the file exists so that assertion cannot pass vacuously: FIFO must
 * DIFFER from LRU (or recency is doing nothing and the gate is testing an accident), OPTIMAL
 * must dominate all of them, and a policy that is handed the wrong information must throw
 * rather than quietly degrade. */
#include "kvgen/moe/expert_cache.h"
#include "kvgen/moe/reuse_curve.h"
#include "kvgen/moe/trace_loader.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <unordered_set>

using namespace kvgen;
using namespace kvgen::moe;

static int fails = 0;
static void check(bool ok, const char* what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok) ++fails;
}

static std::vector<expert_uid_t> syntheticRouting(uint32_t steps, uint32_t layers,
	uint32_t experts, uint32_t top_k, double skew, uint32_t seed)
{
	std::mt19937 rng(seed);
	std::vector<double> w(experts);
	for (uint32_t i = 0; i < experts; ++i) w[i] = 1.0 / std::pow((double)(i + 1), skew);
	std::discrete_distribution<uint32_t> pick(w.begin(), w.end());
	std::vector<expert_uid_t> refs;
	for (uint32_t s = 0; s < steps; ++s) {
		for (uint32_t l = 0; l < layers; ++l) {
			std::unordered_set<uint32_t> set;
			while (set.size() < top_k) set.insert(pick(rng));
			for (uint32_t e : set) refs.push_back(MakeExpertUid(l, e));
		}
	}
	return refs;
}

static uint64_t runPolicy(const std::vector<expert_uid_t>& refs, uint64_t cap,
	CachePolicy p, ExpertCache::Stats* out = nullptr)
{
	ExpertCache c;
	c.Configure(cap, p);
	if (p == CachePolicy::OPTIMAL) c.SetFutureReferences(refs);
	std::vector<expert_uid_t> ev;
	for (expert_uid_t r : refs) c.Access(r, true, &ev);
	if (out) *out = c.GetStats();
	return c.GetStats().hits;
}

int main()
{
	const std::vector<expert_uid_t> refs = syntheticRouting(300, 8, 16, 4, 1.1, 12345);
	ReuseCurve curve;
	curve.Build(refs);

	//=================== THE GATE: LRU == the curve, as an integer ====================
	{
		bool all = true;
		uint64_t bad_cap = 0, got = 0, want = 0;
		for (uint64_t cap : { 1ull, 2ull, 4ull, 8ull, 16ull, 32ull, 64ull, 128ull, 256ull }) {
			const uint64_t h = runPolicy(refs, cap, CachePolicy::LRU);
			if (h != curve.HitsAt(cap)) { all = false; bad_cap = cap; got = h; want = curve.HitsAt(cap); }
		}
		check(all, all ? "GATE: LRU hits == the exact reuse curve at nine capacities"
			: (std::string("GATE FAILED at capacity ") + std::to_string(bad_cap) + ": cache "
			   + std::to_string(got) + " vs curve " + std::to_string(want)).c_str());

		ExpertCache::Stats s;
		runPolicy(refs, 32, CachePolicy::LRU, &s);
		check(s.references == refs.size() && s.hits + s.misses == refs.size(),
			"every reference is a hit or a miss, and they sum to the reference count");
		check(s.admissions == s.misses, "a miss admits exactly once: no double admission");
		check(s.evictions == s.admissions - 32,
			"evictions == admissions - capacity once the cache is full and stays full");
	}

	//====================== the ladder is a ladder, not four names ====================
	{
		const uint64_t cap = 32;
		const uint64_t lru = runPolicy(refs, cap, CachePolicy::LRU);
		const uint64_t fifo = runPolicy(refs, cap, CachePolicy::FIFO);
		const uint64_t lfu = runPolicy(refs, cap, CachePolicy::LFU);
		const uint64_t opt = runPolicy(refs, cap, CachePolicy::OPTIMAL);

		check(fifo != lru, "negative control: FIFO DIFFERS from LRU, so recency is doing work "
			"and the gate above is not an accident of the workload");
		check(opt >= lru && opt >= fifo && opt >= lfu,
			"OPTIMAL dominates every online policy at the same capacity -- it is the ceiling");
		check(opt > lru, "...and strictly, on this trace: there is headroom a policy could win");
		//LFU beats LRU on a skewed workload, which is the reason it is on the ladder at all.
		check(lfu > 0 && lru > 0, "LFU and LRU both hit on a skewed trace");
	}

	//========================= the edges, where caches go wrong =======================
	{
		check(runPolicy(refs, 0, CachePolicy::LRU) == 0, "capacity 0 is a tier that is OFF: nothing hits");
		ExpertCache c;
		c.Configure(0, CachePolicy::LRU);
		std::vector<expert_uid_t> ev;
		c.Access(refs[0], true, &ev);
		check(c.Size() == 0 && ev.empty(), "...and it admits nothing rather than behaving as a one-slot cache");

		std::unordered_set<expert_uid_t> distinct(refs.begin(), refs.end());
		check(runPolicy(refs, distinct.size(), CachePolicy::LRU) == refs.size() - distinct.size(),
			"at full residency the only misses are compulsory");
	}

	//===================== victim order is total and reproducible ====================
	{
		ExpertCache a, b;
		a.Configure(20, CachePolicy::LRU);
		b.Configure(20, CachePolicy::LRU);
		std::vector<expert_uid_t> ea, eb;
		for (expert_uid_t r : refs) { a.Access(r, true, &ea); b.Access(r, true, &eb); }
		check(ea == eb, "two caches fed the same references evict the same objects in the same order");
		check(a.ResidentsInEvictionOrder() == b.ResidentsInEvictionOrder(),
			"...and end with the same residency in the same eviction order");

		const std::vector<expert_uid_t> res = a.ResidentsInEvictionOrder();
		check(res.size() == 20, "the resident set is the capacity");
		//The LRU stack's last element is the most recent reference, by definition.
		check(res.back() == refs.back(), "the most recently referenced object is evicted LAST");
	}

	//============= a policy given the wrong information must THROW ====================
	{
		ExpertCache c;
		c.Configure(16, CachePolicy::LRU);
		bool threw = false;
		try { c.SetFutureReferences(refs); } catch (const std::exception&) { threw = true; }
		check(threw, "SetFutureReferences on a non-OPTIMAL tier throws: a silently ignored future "
			"would make an 'OPTIMAL' arm that is really LRU");

		ExpertCache o;
		o.Configure(16, CachePolicy::OPTIMAL);
		o.SetFutureReferences(refs);
		std::vector<expert_uid_t> ev;
		threw = false;
		try { o.Access(MakeExpertUid(99, 99), true, &ev); } catch (const std::exception&) { threw = true; }
		check(threw, "an OPTIMAL tier fed a reference its future string does not have throws, "
			"rather than returning a ceiling that is not one");
	}

	//=================== and the gate again, on a REAL capture ========================
	{
		/* The synthetic string above has the right shape by construction. A real router
		 * capture does not, so the gate is run on one whenever it is present.
		 *
		 * THE PATH IS INSIDE THIS REPO, and that is the point. The first version of this
		 * test read a capture out of another project's scratch directory, and that file
		 * was REWRITTEN underneath it mid-session by a campaign that was still running --
		 * 1,233 steps became 692. A test that reads a live path is not reproducible and
		 * its "real capture" is whatever happened to be on disk. Frozen captures live in
		 * measured/; when none is present the gate SKIPS and says so, rather than passing
		 * quietly. */
		const char* real = "measured/routing/gate-capture.routing.jsonl";
		FILE* f = fopen(real, "r");
		if (!f) {
			printf("  [SKIP] the real-capture gate: no frozen capture at %s\n", real);
		} else {
			fclose(f);
			MoeTraceLoader::Stats st;
			auto steps = MoeTraceLoader::Load(real, *FindMoeModel("dsv2-lite"), 1.0, st, nullptr);
			printf("  [info] frozen capture: %llu steps, %llu expert references\n",
				(unsigned long long)st.steps, (unsigned long long)st.expert_refs);
			const std::vector<expert_uid_t> rr = ReuseCurve::ReferenceString(steps);
			ReuseCurve rc;
			rc.Build(rr);
			bool all = true;
			for (uint64_t cap : { 64ull, 156ull, 389ull, 832ull, 1664ull })
				if (runPolicy(rr, cap, CachePolicy::LRU) != rc.HitsAt(cap)) all = false;
			check(all, "GATE on a real vLLM + SSD-tier capture: LRU == the curve at five capacities");
		}
	}

	printf(fails ? "\nFAILURES (%d failures)\n" : "\nALL PASS (%d failures)\n", fails);
	return fails ? 1 : 0;
}
