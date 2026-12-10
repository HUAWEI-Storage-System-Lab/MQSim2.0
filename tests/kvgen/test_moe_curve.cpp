/* The MoE demand model: the routing trace's five invariants, and the exact-LRU reuse curve
 * that the engine will be gated against.
 *
 * WHY THIS SUITE EXISTS BEFORE ANY REFERENCE RUN. The curve is a theorem about the trace
 * (Mattson stack distance over a fixed reference string of uniform objects), so the cache
 * model can be proved correct here rather than judged later against a serving stack. Every
 * assertion below therefore has something it would catch, and the two controls are the ones
 * that make the rest non-vacuous: a shuffled reference string must NOT reproduce the curve,
 * and each of the five invariants must actually refuse the shape it names. */
#include "kvgen/moe/reuse_curve.h"
#include "kvgen/moe/trace_loader.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <list>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>

using namespace kvgen;
using namespace kvgen::moe;

static int fails = 0;
static void check(bool ok, const char* what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok) ++fails;
}

//---- a textbook LRU, deliberately naive: the thing the curve must agree with ----------
static uint64_t bruteForceLruHits(const std::vector<expert_uid_t>& refs, size_t cap)
{
	if (cap == 0) return 0;
	std::list<expert_uid_t> lru;                                    //front = most recent
	std::unordered_map<expert_uid_t, std::list<expert_uid_t>::iterator> where;
	uint64_t hits = 0;
	for (expert_uid_t r : refs) {
		auto it = where.find(r);
		if (it != where.end()) {
			++hits;
			lru.erase(it->second);
		} else if (lru.size() == cap) {
			where.erase(lru.back());
			lru.pop_back();
		}
		lru.push_front(r);
		where[r] = lru.begin();
	}
	return hits;
}

/* A reference string with the shape MoE routing actually has: layers scanned in order,
 * every step, with a skewed choice of experts inside each layer. Deterministic. */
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

//---- fixtures -------------------------------------------------------------------------
static std::string writeFixture(const char* name, const std::string& body)
{
	std::string path = std::string("build/.test_moe_") + name + ".jsonl";
	std::ofstream o(path);
	o << body;
	return path;
}

//DeepSeek-V2-Lite, so layer 0 is DENSE and a demand naming it is malformed.
static const MoeModelGeometry& dsv2()
{
	static const MoeModelGeometry* g = FindMoeModel("dsv2-lite");
	return *g;
}

static bool refuses(const std::string& body, const char* name, std::string& why)
{
	MoeTraceLoader::Stats st;
	try {
		MoeTraceLoader::Load(writeFixture(name, body), dsv2(), 1.0, st);
	} catch (const std::exception& e) {
		why = e.what();
		return true;
	}
	return false;
}

int main()
{
	//======================= 1. the curve is the exact LRU count =======================
	{
		const std::vector<expert_uid_t> refs = syntheticRouting(300, 8, 16, 4, 1.1, 12345);
		ReuseCurve c;
		c.Build(refs);

		std::unordered_set<expert_uid_t> distinct(refs.begin(), refs.end());
		check(c.GetStats().references == refs.size(), "the curve counts every reference");
		check(c.GetStats().compulsory == distinct.size(),
			"compulsory misses == distinct objects (first touches miss at every capacity)");

		bool all = true;
		size_t worst = 0;
		for (size_t cap : { (size_t)1, (size_t)2, (size_t)4, (size_t)8, (size_t)16,
		                    (size_t)32, (size_t)64, (size_t)128, (size_t)256 }) {
			const uint64_t want = bruteForceLruHits(refs, cap);
			if (c.HitsAt(cap) != want) { all = false; worst = cap; }
		}
		check(all, all ? "GATE: exact LRU hits at nine capacities, against a brute-force cache"
		               : (std::string("GATE FAILED at capacity ") + std::to_string(worst)).c_str());

		check(c.HitsAt(0) == 0, "capacity 0 hits nothing");
		check(c.HitsAt(1'000'000) == refs.size() - distinct.size(),
			"an unbounded cache misses exactly the compulsory references");

		//---- THE CONTROL: shuffling the string must change the curve ----
		std::vector<expert_uid_t> shuffled = refs;
		std::shuffle(shuffled.begin(), shuffled.end(), std::mt19937(7));
		ReuseCurve s;
		s.Build(shuffled);
		bool differs = false;
		for (size_t cap : { (size_t)2, (size_t)8, (size_t)32, (size_t)64 })
			if (s.HitsAt(cap) != c.HitsAt(cap)) differs = true;
		check(differs, "negative control: a SHUFFLED reference string does not reproduce the curve");
		check(s.GetStats().compulsory == c.GetStats().compulsory,
			"...and it is the ORDER that differs, not the population (same compulsory count)");
	}

	//=========== 2. the cyclic worst case: the knee is at the working set ==============
	{
		/* Every layer demands top_k experts it has never shared with another layer, so the
		 * string is a pure cycle of period layers x top_k. An LRU cache one slot short of
		 * that period hits NOTHING -- the textbook result, and the reason a capacity has
		 * to be compared against the working set before any hit rate is quoted. */
		const uint32_t L = 6, K = 5, PERIOD = L * K;
		std::vector<expert_uid_t> refs;
		for (uint32_t s = 0; s < 40; ++s)
			for (uint32_t l = 0; l < L; ++l)
				for (uint32_t k = 0; k < K; ++k) refs.push_back(MakeExpertUid(l, k));
		ReuseCurve c;
		c.Build(refs);
		check(c.HitsAt(PERIOD - 1) == 0, "cyclic: a cache one slot below layers x top_k hits NOTHING");
		check(c.HitsAt(PERIOD) == refs.size() - PERIOD,
			"cyclic: at exactly layers x top_k every non-compulsory reference hits");
		check(c.HitsAt(PERIOD) == bruteForceLruHits(refs, PERIOD), "...and brute force agrees");
	}

	//======================= 3. the loader: a well-formed trace ========================
	{
		const std::string ok =
			R"({"timestamp_ns": 1000, "step": 0, "phase": "prefill", "batch_tokens": 2, "request_ids": [0], "layers": [{"layer": 1, "experts": [3, 7, 11, 20, 44, 61], "tokens": [2,2,2,2,2,2]}, {"layer": 2, "experts": [0, 5, 9, 33, 41, 58], "tokens": [2,2,2,2,2,2]}]})" "\n"
			R"({"timestamp_ns": 2000, "step": 1, "phase": "decode", "batch_tokens": 1, "request_ids": [0], "layers": [{"layer": 1, "experts": [3, 7, 11, 20, 44, 62]}]})" "\n";
		MoeTraceLoader::Stats st;
		auto steps = MoeTraceLoader::Load(writeFixture("ok", ok), dsv2(), 1.0, st);
		check(steps.size() == 2, "two step records load");
		check(st.layer_demands == 3 && st.expert_refs == 18, "3 layer demands, 18 expert references");
		check(st.prefill_steps == 1 && st.decode_steps == 1, "phases are read");
		check(st.distinct_experts == 13, "13 distinct (layer, expert) pairs: layer 1's sets overlap in 5");
		check(steps[0].arrival == 1000 && steps[1].arrival == 2000, "timestamp_ns is nanoseconds");
		check(st.max_batch_tokens == 2, "batch_tokens is read");
		check(!st.cadence_captured, "no layer times here, so the trace carries no cadence");
		check(st.folded_layer_records == 0, "nothing was folded: these are step records");

		ReuseCurve c;
		c.Build(ReuseCurve::ReferenceString(steps));
		check(c.GetStats().references == 18, "the reference string is one entry per expert per demand");
	}

	//=============== 4. the five invariants, each refusing its own shape ===============
	{
		std::string why;
		const char* T = R"({"timestamp_ns": 1, "batch_tokens": %s, "layers": [{"layer": %s, "experts": [%s]%s}]})";
		char buf[512];

		//1: a duplicate expert -- the per-TOKEN shape
		snprintf(buf, sizeof buf, T, "2", "1", "3, 7, 3, 11, 20, 44", "");
		check(refuses(std::string(buf) + "\n", "dup", why) && why.find("PER-TOKEN") != std::string::npos,
			"invariant 1: a duplicate expert is refused as a per-token record");

		//2: more experts than min(E, top_k x batch) -- the per-REQUEST shape
		snprintf(buf, sizeof buf, T, "1", "1", "0,1,2,3,4,5,6", "");
		check(refuses(std::string(buf) + "\n", "over", why) && why.find("per-request") != std::string::npos,
			"invariant 2: 7 experts at batch 1, top_k 6 is refused as a per-request record");

		//3: an expert id outside the geometry
		snprintf(buf, sizeof buf, T, "1", "1", "0,1,2,3,4,64", "");
		check(refuses(std::string(buf) + "\n", "range", why) && why.find("outside") != std::string::npos,
			"invariant 3: an expert id at or above E is refused");

		//4: a DENSE layer -- DeepSeek-V2-Lite's layer 0 has no router at all
		snprintf(buf, sizeof buf, T, "1", "0", "0,1,2,3,4,5", "");
		check(refuses(std::string(buf) + "\n", "dense", why) && why.find("not an MoE layer") != std::string::npos,
			"invariant 4: a demand on the dense layer 0 is refused");

		//5: token counts that are not the batch's
		snprintf(buf, sizeof buf, T, "2", "1", "0,1,2,3,4,5", ", \"tokens\": [1,1,1,1,1,1]");
		check(refuses(std::string(buf) + "\n", "tok", why) && why.find("token-expert pairs") != std::string::npos,
			"invariant 5: 6 token-expert pairs at batch 2 x top_k 6 = 12 is refused");

		//and the parallel-array check
		snprintf(buf, sizeof buf, T, "1", "1", "0,1,2,3,4,5", ", \"tokens\": [1,1,1]");
		check(refuses(std::string(buf) + "\n", "tokn", why) && why.find("token counts for") != std::string::npos,
			"...and a tokens[] of the wrong length is refused");

		//---- THE CONTROL: the same shape, made legal, must LOAD ----
		snprintf(buf, sizeof buf, T, "1", "1", "0,1,2,3,4,5", ", \"tokens\": [1,1,1,1,1,1]");
		MoeTraceLoader::Stats st;
		bool loaded = true;
		try { MoeTraceLoader::Load(writeFixture("legal", std::string(buf) + "\n"), dsv2(), 1.0, st); }
		catch (...) { loaded = false; }
		check(loaded && st.layer_demands == 1,
			"negative control: the same record made legal LOADS, so the refusals are not blanket");
	}

	//====================== 5. a silently ignored flag is refused ======================
	{
		std::string why;
		const std::string body =
			R"({"timestamp_ns": 1000, "batch_tokens": 1, "layers": [{"layer": 1, "experts": [0,1,2,3,4,5]}]})" "\n";
		MoeTraceLoader::Stats st;
		bool threw = false;
		try { MoeTraceLoader::Load(writeFixture("scale", body), dsv2(), 1e-3, st); }
		catch (const std::exception& e) { threw = true; why = e.what(); }
		check(threw && why.find("1e9") != std::string::npos,
			"a --time-scale against a timestamp_ns trace is REFUSED, not ignored (the two differ by 1e9)");
	}

	//=============== 6. bare per-layer records fold into steps ========================
	{
		/* What a router hook emits with no step wrapper. The fold is an INFERENCE -- a new
		 * step begins when the layer id stops increasing -- and the stats say so. */
		const std::string body =
			R"({"timestamp_ns": 100, "layer": 1, "experts": [0,1,2,3,4,5]})" "\n"
			R"({"timestamp_ns": 200, "layer": 2, "experts": [0,1,2,3,4,5]})" "\n"
			R"({"timestamp_ns": 300, "layer": 1, "experts": [6,7,8,9,10,11]})" "\n"
			R"({"timestamp_ns": 400, "layer": 2, "experts": [6,7,8,9,10,11]})" "\n";
		MoeTraceLoader::Stats st;
		auto steps = MoeTraceLoader::Load(writeFixture("fold", body), dsv2(), 1.0, st);
		check(steps.size() == 2, "four per-layer records fold into two steps at the layer-id reset");
		check(st.folded_layer_records == 4, "and the stats say the boundaries were inferred, not captured");
		check(steps[0].arrival == 100 && steps[1].arrival == 300, "a step's arrival is its first layer's");
		check(steps[0].layers[1].layer_time == 200, "each record's own timestamp becomes its layer's time");
		check(st.cadence_captured, "every layer is timed, so this trace DOES carry a cadence");

		//mixing the two shapes in one file is refused
		std::string why;
		check(refuses(body + R"({"timestamp_ns": 500, "layers": [{"layer": 1, "experts": [0]}]})" "\n",
			"mixed", why) && why.find("cannot be mixed") != std::string::npos,
			"a step record after per-layer records is refused: the two shapes cannot be mixed");
	}

	//============ 7. batch_tokens derived from the token counts when absent ===========
	{
		const std::string body =
			R"({"timestamp_ns": 1, "layers": [{"layer": 1, "experts": [0,1,2,3,4,5], "tokens": [2,2,2,2,2,2]}]})" "\n";
		MoeTraceLoader::Stats st;
		auto steps = MoeTraceLoader::Load(writeFixture("derive", body), dsv2(), 1.0, st);
		check(steps[0].batch_tokens == 2,
			"batch_tokens absent is DERIVED from sum(tokens)/top_k = 12/6, so invariant 2 keeps its teeth");
		check(st.records_without_batch == 0, "...and the trace is not counted as batch-less");

		//with neither, the guard degrades and the stats have to say so
		const std::string bare =
			R"({"timestamp_ns": 1, "layers": [{"layer": 1, "experts": [0,1,2,3,4,5]}]})" "\n";
		MoeTraceLoader::Stats st2;
		MoeTraceLoader::Load(writeFixture("bare", bare), dsv2(), 1.0, st2);
		check(st2.records_without_batch == 1,
			"with neither batch_tokens nor tokens, the weakened guard is COUNTED rather than hidden");
	}

	printf(fails ? "\nFAILURES (%d failures)\n" : "\nALL PASS (%d failures)\n", fails);
	return fails ? 1 : 0;
}
