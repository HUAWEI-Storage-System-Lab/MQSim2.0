/* The MoE engine.
 *
 * Two GATED IDENTITIES carry this suite, and both are theorems about LRU rather than
 * comparisons against anything:
 *
 *   INCLUSIVE_ON_DEMAND      every demand references both tiers, so the host is an LRU over
 *                            the whole reference string and SSD loads == the curve's misses
 *                            at the HOST capacity, whatever the GPU above it does.
 *   EXCLUSIVE_WITH_DEMOTION  the host sees only GPU misses and takes GPU victims at its most
 *                            recent end, so the pair behaves as ONE LRU of the summed
 *                            capacity and SSD loads == the curve's misses at gpu + host.
 *
 * Which composition a real system does is a measurement. That both are exact here is what
 * makes that measurement worth taking: whichever answer it gives, the engine already
 * reproduces it without a fitted parameter. */
#include "kvgen/moe/reuse_curve.h"
#include "kvgen/moe/trace_loader.h"
#include "kvgen/moe/workload.h"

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

static const MoeModelGeometry& dsv2() { return *FindMoeModel("dsv2-lite"); }

//A batch-1 decode trace with skewed routing: 26 MoE layers, top_k 6 of 64.
static std::vector<RoutingStep> trace(uint32_t nsteps, uint32_t seed, double skew = 1.1)
{
	std::mt19937 rng(seed);
	std::vector<double> w(64);
	for (uint32_t i = 0; i < 64; ++i) w[i] = 1.0 / std::pow((double)(i + 1), skew);
	std::discrete_distribution<uint32_t> pick(w.begin(), w.end());
	std::vector<RoutingStep> steps;
	for (uint32_t s = 0; s < nsteps; ++s) {
		RoutingStep st;
		st.step = s;
		st.arrival = (time_ns_t)s * 1'000'000;       //1 ms apart
		st.phase = RoutingPhase::DECODE;
		st.batch_tokens = 1;
		for (layer_id_t l = 1; l < 27; ++l) {
			LayerDemand d;
			d.layer = l;
			std::unordered_set<uint32_t> set;
			while (set.size() < 6) set.insert(pick(rng));
			for (uint32_t e : set) d.experts.push_back(e);
			st.layers.push_back(d);
		}
		steps.push_back(st);
	}
	return steps;
}

static ExpertPlacement::Config placeCfg()
{
	ExpertPlacement::Config c;
	c.arena_start = 0;
	c.arena_end = 200ull * 1024 * 1024 * 1024 / 512;
	c.expert_bytes = ExpertBytes(dsv2());
	c.policy = PlacementPolicy::LAYER_MAJOR;
	return c;
}

static MoeWorkload::Config engineCfg(uint64_t gpu, uint64_t host, TierComposition comp)
{
	MoeWorkload::Config c;
	c.geom = dsv2();
	c.expert_bytes = ExpertBytes(dsv2());
	c.gpu_cache_experts = gpu;
	c.host_cache_experts = host;
	c.composition = comp;
	c.max_sectors_per_io = 256;          //this box: max_hw_sectors_kb 128
	c.xfer_kib = 1024;
	c.stage_writes = false;              //serving traffic only unless a test asks
	return c;
}

static MoeWorkload::Stats run(const std::vector<RoutingStep>& steps, uint64_t gpu,
	uint64_t host, TierComposition comp, ExpertPlacement& p,
	std::vector<IoOp>* out = nullptr)
{
	MoeWorkload w;
	w.Configure(engineCfg(gpu, host, comp), &p);
	w.LoadTrace(steps);
	std::vector<IoOp> ops;
	time_ns_t now = 0;
	while (!w.Exhausted()) { now = std::max(now, w.NextStepTime()); w.NextStep(now, ops); }
	if (out) *out = ops;
	return w.GetStats();
}

int main()
{
	ExpertPlacement place;
	place.Build(placeCfg(), dsv2(), {}, {});
	const auto steps = trace(400, 99);
	ReuseCurve curve;
	curve.Build(ReuseCurve::ReferenceString(steps));

	//================== GATE 1: inclusive == the curve at the HOST capacity ===========
	{
		bool all = true, gpu_ever_hit = false;
		std::string first_bad;
		/* Pairs, not a fixed GPU: the identity has to hold where the GPU tier is doing a
		 * lot of work as well as where it is doing none. Below the 156-expert working set
		 * the GPU hits nothing at all, so a gate run only there would pass for the wrong
		 * reason -- `gpu_ever_hit` is asserted afterwards so it cannot. */
		for (auto pr : { std::make_pair(50ull, 64ull), std::make_pair(50ull, 156ull),
		                 std::make_pair(156ull, 300ull), std::make_pair(300ull, 600ull),
		                 std::make_pair(600ull, 1664ull) }) {
			const auto st = run(steps, pr.first, pr.second, TierComposition::INCLUSIVE_ON_DEMAND, place);
			if (st.gpu_hits > 0) gpu_ever_hit = true;
			if (st.ssd_loads != curve.MissesAt(pr.second)) {
				all = false;
				if (first_bad.empty()) first_bad = "gpu " + std::to_string(pr.first) + " host "
					+ std::to_string(pr.second) + ": engine " + std::to_string(st.ssd_loads)
					+ " vs curve " + std::to_string(curve.MissesAt(pr.second));
			}
		}
		check(all, all ? "GATE: inclusive tiers -- SSD loads == the curve's misses at the HOST capacity"
		               : ("GATE FAILED, " + first_bad).c_str());
		check(gpu_ever_hit, "...and the gate was run where the GPU tier actually hits, not only below "
			"the working set where it cannot");

		//...and it really is independent of the GPU above it, which is the claim.
		const auto a = run(steps, 50, 300, TierComposition::INCLUSIVE_ON_DEMAND, place);
		const auto b = run(steps, 300, 300, TierComposition::INCLUSIVE_ON_DEMAND, place);
		check(a.ssd_loads == b.ssd_loads,
			"...and the SSD load count does not move when the GPU tier changes 6x");
		check(a.gpu_hits != b.gpu_hits, "negative control: the GPU tier DID change something");

		/* THE CONSTRAINT THAT MAKES THE IDENTITY TRUE, found by this test. A host tier
		 * smaller than the GPU tier is not an inclusive hierarchy at all -- the GPU then
		 * holds objects the host has dropped -- so the engine refuses it rather than
		 * reporting a number under a name that does not describe it. */
		bool threw = false;
		try { run(steps, 400, 300, TierComposition::INCLUSIVE_ON_DEMAND, place); }
		catch (const std::exception&) { threw = true; }
		check(threw, "an inclusive hierarchy whose host tier is SMALLER than its GPU tier is refused");
		bool ok_equal = true;
		try { run(steps, 300, 300, TierComposition::INCLUSIVE_ON_DEMAND, place); }
		catch (...) { ok_equal = false; }
		check(ok_equal, "negative control: equal capacities are fine, so the refusal is not blanket");
	}

	//============ GATE 2: exclusive == the curve at the SUMMED capacity ===============
	{
		bool all = true;
		std::string first_bad;
		for (auto pair : { std::make_pair(50ull, 100ull), std::make_pair(100ull, 200ull),
		                   std::make_pair(156ull, 300ull), std::make_pair(200ull, 600ull) }) {
			const auto st = run(steps, pair.first, pair.second, TierComposition::EXCLUSIVE_WITH_DEMOTION, place);
			const uint64_t want = curve.MissesAt(pair.first + pair.second);
			if (st.ssd_loads != want) {
				all = false;
				if (first_bad.empty()) first_bad = std::to_string(pair.first) + "+"
					+ std::to_string(pair.second) + ": engine " + std::to_string(st.ssd_loads)
					+ " vs curve " + std::to_string(want);
			}
		}
		check(all, all ? "GATE: exclusive tiers with demotion behave as ONE LRU of the summed capacity"
		               : ("GATE FAILED, " + first_bad).c_str());

		//The two compositions must DIFFER, or neither gate means anything.
		const auto inc = run(steps, 100, 300, TierComposition::INCLUSIVE_ON_DEMAND, place);
		const auto exc = run(steps, 100, 300, TierComposition::EXCLUSIVE_WITH_DEMOTION, place);
		check(inc.ssd_loads != exc.ssd_loads,
			"negative control: the two compositions give DIFFERENT SSD load counts, so which one "
			"a real system does is a measurement worth taking");
	}

	//================= GATE 3: the GPU tier is an LRU over the demands ================
	{
		for (uint64_t gpu : { 64ull, 156ull, 400ull }) {
			const auto st = run(steps, gpu, 1664, TierComposition::INCLUSIVE_ON_DEMAND, place);
			if (st.gpu_hits != curve.HitsAt(gpu)) {
				check(false, "GATE: GPU hits == the curve at the GPU capacity");
				break;
			}
			if (gpu == 400ull) check(true, "GATE: GPU hits == the curve at the GPU capacity");
		}
	}

	//========== GATE 4: a PER-LAYER pool is the sum of the per-layer curves ===========
	{
		/* The reference system allocates one expert-weight pool per MoE layer, so a layer's
		 * slots cannot hold another layer's expert. That is a different cache from a global
		 * one of the same total size, and it has its own identity: the demands reaching the
		 * device are the SUM over layers of that layer's own curve at the per-layer
		 * capacity. */
		const auto per_layer = ReuseCurve::PerLayer(steps);
		bool all = true;
		std::string first_bad;
		for (uint64_t cap : { 2ull, 4ull, 8ull, 16ull, 32ull, 64ull }) {
			MoeWorkload w;
			auto c = engineCfg(cap, 0, TierComposition::INCLUSIVE_ON_DEMAND);
			c.gpu_cache_per_layer = true;
			w.Configure(c, &place);
			w.LoadTrace(steps);
			std::vector<IoOp> ops;
			time_ns_t now = 0;
			while (!w.Exhausted()) { now = std::max(now, w.NextStepTime()); w.NextStep(now, ops); }
			const uint64_t want = ReuseCurve::SumMissesAt(per_layer, cap);
			if (w.GetStats().ssd_loads != want) {
				all = false;
				if (first_bad.empty()) first_bad = "cap " + std::to_string(cap) + ": engine "
					+ std::to_string(w.GetStats().ssd_loads) + " vs sum-of-curves "
					+ std::to_string(want);
			}
		}
		check(all, all ? "GATE: a per-layer pool -- SSD loads == the SUM of the per-layer curves"
		               : ("GATE FAILED, " + first_bad).c_str());

		/* THE CONTROL. A per-layer pool of C slots must NOT behave like a global cache of
		 * C x layers slots, or the distinction the reference forces on us would be empty. */
		MoeWorkload pl, gl;
		auto cp = engineCfg(8, 0, TierComposition::INCLUSIVE_ON_DEMAND);
		cp.gpu_cache_per_layer = true;
		pl.Configure(cp, &place);
		pl.LoadTrace(steps);
		auto cg = engineCfg(8 * 26, 0, TierComposition::INCLUSIVE_ON_DEMAND);
		gl.Configure(cg, &place);
		gl.LoadTrace(steps);
		std::vector<IoOp> a2, b2;
		time_ns_t now = 0;
		while (!pl.Exhausted()) { now = std::max(now, pl.NextStepTime()); pl.NextStep(now, a2); }
		now = 0;
		while (!gl.Exhausted()) { now = std::max(now, gl.NextStepTime()); gl.NextStep(now, b2); }
		check(pl.GetStats().ssd_loads != gl.GetStats().ssd_loads,
			"negative control: 26 pools of 8 is NOT the same cache as one pool of 208, so "
			"modelling the reference's per-layer pool as a global one would compare two policies");
	}

	//===================== the counters and the event stream agree ====================
	{
		MoeWorkload w;
		w.Configure(engineCfg(100, 300, TierComposition::INCLUSIVE_ON_DEMAND), &place);
		w.LoadTrace(steps);
		std::vector<IoOp> ops;
		time_ns_t now = 0;
		while (!w.Exhausted()) { now = std::max(now, w.NextStepTime()); w.NextStep(now, ops); }
		const auto& st = w.GetStats();

		uint64_t d_gpu = 0, d_host = 0, d_disk = 0, e_gpu = 0, e_host = 0;
		for (const ExpertEvent& e : w.Events()) {
			if (e.kind == ExpertEventKind::DEMAND) {
				if (e.tier == Tier::GPU) ++d_gpu;
				else if (e.tier == Tier::HOST) ++d_host;
				else ++d_disk;
			} else if (e.kind == ExpertEventKind::EVICT) {
				if (e.tier == Tier::GPU) ++e_gpu; else ++e_host;
			}
		}
		check(d_gpu == st.gpu_hits && d_host == st.host_hits && d_disk == st.ssd_loads,
			"the logical event stream and the engine's counters agree on every tier");
		check(e_gpu == st.gpu_evictions && e_host == st.host_evictions,
			"...and on both tiers' evictions");
		check(d_gpu + d_host + d_disk == st.expert_demands,
			"every demand is served by exactly one tier");
		check(st.layer_demands == steps.size() * 26 && st.expert_demands == steps.size() * 26 * 6,
			"one layer demand per MoE layer per step, six experts each");
	}

	//========================= what the device actually sees ==========================
	{
		std::vector<IoOp> ops;
		const auto st = run(steps, 100, 300, TierComposition::INCLUSIVE_ON_DEMAND, place, &ops);
		const uint64_t footprint = ExpertBytes(dsv2());
		const uint64_t per_expert = footprint / (256ull * 512);
		check(per_expert == 132, "one DeepSeek-V2-Lite expert is 132 commands at this box's 128 KiB ceiling");
		check(st.device_reads == st.ssd_loads * per_expert,
			"every SSD load becomes exactly that many device reads: the split is not lossy");
		check(st.read_bytes == st.ssd_loads * footprint, "and the bytes are the footprint, exactly");
		bool sized = true, typed = true;
		for (const IoOp& o : ops) {
			if (o.sectors > 256) sized = false;
			if (o.type != OpType::READ || o.kind != OpKind::EXPERT_DEMAND_READ) typed = false;
		}
		check(sized, "no command exceeds the device's ceiling");
		check(typed, "with staging off, serving produces reads only -- expert weights are immutable");
		//split_index/count let a consumer tell when one expert's last piece landed
		bool split_ok = true;
		for (const IoOp& o : ops) if (o.split_count != per_expert || o.split_index >= per_expert) split_ok = false;
		check(split_ok, "every command names which piece of its expert it is");
	}

	//===================== staging: the model load is real traffic ====================
	{
		MoeWorkload w;
		auto c = engineCfg(100, 300, TierComposition::INCLUSIVE_ON_DEMAND);
		c.stage_writes = true;
		w.Configure(c, &place);
		w.LoadTrace(steps);
		std::vector<IoOp> ops;
		time_ns_t now = 0;
		while (!w.Exhausted()) { now = std::max(now, w.NextStepTime()); w.NextStep(now, ops); }
		const auto& st = w.GetStats();
		check(st.staged_experts == ExpertPopulation(dsv2()), "staging writes the whole store, once");
		check(st.write_bytes == ExpertPopulation(dsv2()) * ExpertBytes(dsv2()),
			"...and its bytes are the store's size exactly");
		uint64_t writes = 0;
		for (const IoOp& o : ops) if (o.type == OpType::WRITE) ++writes;
		check(writes == st.device_writes && writes > 0, "the staging writes reach the op stream");
	}

	//================= Reset() gives a fresh object, not a partly-cleared one =========
	{
		MoeWorkload a, b;
		a.Configure(engineCfg(100, 300, TierComposition::INCLUSIVE_ON_DEMAND), &place);
		a.LoadTrace(steps);
		std::vector<IoOp> oa;
		time_ns_t now = 0;
		while (!a.Exhausted()) { now = std::max(now, a.NextStepTime()); a.NextStep(now, oa); }
		a.Reset();
		std::vector<IoOp> oa2;
		now = 0;
		while (!a.Exhausted()) { now = std::max(now, a.NextStepTime()); a.NextStep(now, oa2); }

		b.Configure(engineCfg(100, 300, TierComposition::INCLUSIVE_ON_DEMAND), &place);
		b.LoadTrace(steps);
		std::vector<IoOp> ob;
		now = 0;
		while (!b.Exhausted()) { now = std::max(now, b.NextStepTime()); b.NextStep(now, ob); }

		bool same = oa2.size() == ob.size();
		if (same) for (size_t i = 0; i < ob.size(); ++i)
			if (oa2[i].lba != ob[i].lba || oa2[i].time != ob[i].time || oa2[i].sectors != ob[i].sectors) same = false;
		check(same, "Reset() equals a fresh object: a re-run produces the identical op stream");
		check(a.GetStats().ssd_loads == b.GetStats().ssd_loads, "...and the identical counters");
	}

	//============== the placement policy moves addresses and NOTHING else =============
	{
		std::vector<IoOp> a, b;
		ExpertPlacement q;
		auto pc = placeCfg();
		pc.policy = PlacementPolicy::RANDOM;
		q.Build(pc, dsv2(), {}, {});
		const auto sa = run(steps, 100, 300, TierComposition::INCLUSIVE_ON_DEMAND, place, &a);
		const auto sb = run(steps, 100, 300, TierComposition::INCLUSIVE_ON_DEMAND, q, &b);
		check(sa.ssd_loads == sb.ssd_loads && sa.device_reads == sb.device_reads
			&& sa.read_bytes == sb.read_bytes,
			"a different placement policy changes no count and no byte");
		bool times_same = a.size() == b.size(), addrs_differ = false;
		for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
			if (a[i].time != b[i].time || a[i].sectors != b[i].sectors) times_same = false;
			if (a[i].lba != b[i].lba) addrs_differ = true;
		}
		check(times_same, "...nor any submission time or size");
		check(addrs_differ, "...and it DOES move the addresses, so the arm is not inert");
	}

	//====================== the closed loop stretches the schedule ====================
	{
		/* With a service model on, a demand miss cannot land before its own service time,
		 * so under a closed loop the next layer waits and the run gets LONGER. Open loop
		 * absorbs the same delay silently -- which is exactly why an open-loop slack
		 * figure is not a prediction of anything. */
		auto c = engineCfg(20, 40, TierComposition::INCLUSIVE_ON_DEMAND);
		c.svc_overhead_us = 50.0;
		c.svc_bandwidth_mbps = 2000.0;
		c.layer_compute_us = 100.0;
		c.io_queue_depth = 4;

		MoeWorkload open_w, closed_w;
		c.stall_propagates = false;
		open_w.Configure(c, &place);
		open_w.LoadTrace(trace(60, 5));
		c.stall_propagates = true;
		closed_w.Configure(c, &place);
		closed_w.LoadTrace(trace(60, 5));

		std::vector<IoOp> oo, oc;
		time_ns_t now = 0;
		while (!open_w.Exhausted()) { now = std::max(now, open_w.NextStepTime()); open_w.NextStep(now, oo); }
		now = 0;
		for (; !closed_w.Exhausted(); ) {
			now = std::max(now, closed_w.NextStepTime());
			closed_w.NextStep(now, oc);
			now = closed_w.GetStats().last_fill_landing;
		}
		const time_ns_t span_open = oo.back().time - oo.front().time;
		const time_ns_t span_closed = oc.back().time - oc.front().time;
		check(span_closed > span_open,
			"closed loop: storage delay STRETCHES the schedule instead of vanishing into it");
		check(open_w.GetStats().ssd_loads == closed_w.GetStats().ssd_loads,
			"...while the demand sequence itself is unchanged -- the trace is replayed, not re-routed");
		check(closed_w.GetStats().deadline_misses > 0,
			"a demand miss cannot meet a deadline that is its own layer's start: the baseline "
			"every prefetch arm is measured against");
	}

	printf(fails ? "\nFAILURES (%d failures)\n" : "\nALL PASS (%d failures)\n", fails);
	return fails ? 1 : 0;
}
