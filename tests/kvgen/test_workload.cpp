/* End-to-end tests for the workload engine, against the real traces.
 *
 * The load-bearing one is CORRECTNESS GATE: with an arena large enough that nothing is
 * ever evicted, the achieved prefix hit ratio must equal the ratio computed from the
 * trace alone. If those disagree, the replay is wrong and every downstream number
 * is void. */
#include "kvgen/backend.h"
#include "kvgen/workload.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace kvgen;

static int fails = 0;
static void check(bool ok, const char* what)
{
	printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok) ++fails;
}

// DeepSeek-V4: 43 layers x (512 latent + 64 rope) x 2 B
static constexpr uint64_t kDsv4BytesPerToken = 43ull * 576ull * 2ull;

static KvWorkload::Config baseConfig()
{
	KvWorkload::Config c;
	c.kv_bytes_per_token = kDsv4BytesPerToken;
	c.block_tokens = 512;
	c.layers_stored = 1;
	c.max_sectors_per_io = 2048;
	c.save_unfull_chunk = false;
	c.layout = LayoutPolicy::LOG_ARENA;
	/* The library default is ON_COMPLETION (LMCache's semantics), which makes the hit
	 * count depend on when writes land. These tests exercise the reuse LOOKUP, the
	 * layout policies and the sizing, so they pin visibility to IMMEDIATE and test the
	 * completion model separately below. The correctness gate in particular compares
	 * against the trace's own infinite-cache ceiling, which assumes every write is
	 * visible at once. */
	c.write_visibility = WriteVisibility::IMMEDIATE;
	return c;
}

static void runAll(KvWorkload& w, uint64_t& ops_total)
{
	std::vector<IoOp> ops;
	ops_total = 0;
	while (!w.Exhausted()) {
		ops.clear();
		const time_ns_t now = w.NextArrival();
		w.NextRequest(now, ops);
		ops_total += ops.size();
	}
}

int main(int argc, char** argv)
{
	if (argc < 2) {
		printf("usage: test_workload <trace-dir>\n");
		return 2;
	}
	const std::string dir = argv[1];
	const std::string conv = dir + "/conversation_trace.jsonl";
	/* A trace that IDENTIFIES SESSIONS, optional. Mooncake does not, so any
	 * session-clustering assertion is vacuous on it -- and a vacuous pass is
	 * indistinguishable from a real one, which is worse than no test. Qwen-Bailian
	 * carries chat_id/parent_chat_id, so pass its path as argv[2] to make the
	 * SESSION_CLUSTER invariant mean something. */
	const std::string sess_trace = (argc > 2) ? argv[2] : std::string();

	// ---- 1. the correctness gate: huge arena, nothing evicted ----
	{
		KvWorkload w;
		// 182,790 distinct blocks x 24.19 MiB ~= 4.22 TiB; give it 8 TiB of sectors.
		const lba_t arena = (lba_t)(8ull * kTiB / kSectorBytes);
		w.Configure(baseConfig(), 0, arena);
		w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 4242, 1e-3);
		uint64_t ops = 0;
		runAll(w, ops);
		const auto& s = w.GetStats();
		const auto& t = w.GetTraceStats();
		//save_unfull_chunk is false here, so the no-tail ceiling is the right target.
		printf("    predicted(no-tail) %.4f%%  [ceiling with tails %.4f%%]  achieved %.4f%%  "
			"wraps %llu  evicted %llu\n",
			t.predicted_hit_ratio_no_tail * 100, t.predicted_hit_ratio * 100,
			s.AchievedHitRatio() * 100,
			(unsigned long long)w.GetAllocator().Wraps(),
			(unsigned long long)s.blocks_evicted);
		check(w.GetAllocator().Wraps() == 0, "no arena wrap with an 8 TiB arena");
		check(s.blocks_evicted == 0, "nothing evicted");
		check(std::fabs(s.AchievedHitRatio() - t.predicted_hit_ratio_no_tail) < 1e-9,
			"CORRECTNESS GATE: achieved hit ratio == predicted (no-tail convention)");
		check(s.requests_replayed == t.requests, "every request replayed");
		check(s.block_refs == t.block_refs, "block references match the trace");
		check(ops > 0 && s.read_ops > 0 && s.write_ops > 0, "both reads and writes emitted");
	}

	// ---- 2. tail-block handling matches LMCache's switch ----
	{
		KvWorkload a, b;
		const lba_t arena = (lba_t)(8ull * kTiB / kSectorBytes);
		auto ca = baseConfig(); ca.save_unfull_chunk = false;
		auto cb = baseConfig(); cb.save_unfull_chunk = true;
		a.Configure(ca, 0, arena); a.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
		b.Configure(cb, 0, arena); b.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
		uint64_t oa = 0, ob = 0;
		runAll(a, oa); runAll(b, ob);
		printf("    tails skipped %llu (off) vs written %llu (on); writes %llu vs %llu\n",
			(unsigned long long)a.GetStats().tail_blocks_skipped,
			(unsigned long long)b.GetStats().tail_blocks_written,
			(unsigned long long)a.GetStats().block_writes,
			(unsigned long long)b.GetStats().block_writes);
		check(a.GetStats().tail_blocks_written == 0, "save_unfull_chunk=false writes no tails");
		check(b.GetStats().tail_blocks_written > 0, "save_unfull_chunk=true writes tails");
		check(b.GetStats().block_writes > a.GetStats().block_writes,
			"storing tails increases write count");
	}

	// ---- 3. layer-wise multiplies I/O count without changing bytes ----
	{
		const lba_t arena = (lba_t)(8ull * kTiB / kSectorBytes);
		KvWorkload one, many;
		auto c1 = baseConfig(); c1.max_sectors_per_io = kMaxSectorsPerCommand;
		auto c43 = c1; c43.layers_stored = 43;
		one.Configure(c1, 0, arena);  one.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
		many.Configure(c43, 0, arena); many.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
		uint64_t o1 = 0, o43 = 0;
		runAll(one, o1); runAll(many, o43);
		const auto& s1 = one.GetStats();
		const auto& s43 = many.GetStats();
		printf("    ops %llu (whole-block) vs %llu (43 layers) = %.1fx;  bytes %llu vs %llu\n",
			(unsigned long long)o1, (unsigned long long)o43, (double)o43 / (double)o1,
			(unsigned long long)(s1.read_bytes + s1.write_bytes),
			(unsigned long long)(s43.read_bytes + s43.write_bytes));
		check(o43 > o1 * 20, "layer-wise emits far more operations");
		check(s1.read_bytes + s1.write_bytes == s43.read_bytes + s43.write_bytes,
			"total bytes are IDENTICAL: layer-wise changes shape, not volume");
		check(s1.AchievedHitRatio() == s43.AchievedHitRatio(), "hit ratio unchanged by layering");
	}

	// ---- 4. a small arena must evict, and the hit ratio must fall below the ceiling ----
	{
		KvWorkload w;
		const lba_t arena = (lba_t)(400ull * kGiB / kSectorBytes);   // ~10% of the working set
		w.Configure(baseConfig(), 0, arena);
		w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
		uint64_t ops = 0;
		runAll(w, ops);
		const auto& s = w.GetStats();
		const double pred = w.GetTraceStats().predicted_hit_ratio;
		printf("    400 GiB arena: wraps %llu  evicted %llu  achieved %.2f%% vs ceiling %.2f%%\n",
			(unsigned long long)w.GetAllocator().Wraps(),
			(unsigned long long)s.blocks_evicted, s.AchievedHitRatio() * 100, pred * 100);
		check(w.GetAllocator().Wraps() > 0, "small arena wraps");
		check(s.blocks_evicted > 0, "small arena evicts");
		check(s.AchievedHitRatio() < pred, "capacity pressure lowers the hit ratio");
		check(s.AchievedHitRatio() > 0.15, "but substantial reuse survives at 10% of the working set");
	}

	// ---- 5. NVMe transfer ceiling is respected ----
	{
		KvWorkload w;
		const lba_t arena = (lba_t)(8ull * kTiB / kSectorBytes);
		auto c = baseConfig(); c.max_sectors_per_io = kMaxSectorsPerCommand;
		w.Configure(c, 0, arena);
		w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
		std::vector<IoOp> ops;
		bool over = false;
		size_t seen = 0;
		while (!w.Exhausted() && seen < 20000) {
			ops.clear();
			w.NextRequest(w.NextArrival(), ops);
			for (const IoOp& o : ops) {
				if (o.sectors > kMaxSectorsPerCommand) over = true;
			}
			seen += ops.size();
		}
		check(!over, "no operation exceeds the 65,535-sector NVMe NLB ceiling");
	}

	/* ---- stage 6: when a write becomes submittable ----
	 *
	 * A transformer prefill runs layer by layer over all tokens, so layer L's KV exists
	 * for every block once layer L completes. Layer-wise storage can therefore release
	 * slice L after layer L and overlap the rest of the pass; whole-block storage cannot
	 * release anything until the pass ends. Stamping both at arrival -- which is what the
	 * engine did before stage 6 -- credits whole-block with an overlap it never gets. */
	{
		printf("\nSTAGE 6: write submission tracks forward-pass progress\n");
		const time_ns_t layer_ns = 2'000'000;   //2 ms per layer
		const uint32_t model_layers = 43;

		//---- layer-wise: slice L submittable one layer-time after slice L-1 ----
		KvWorkload lw;
		{
			auto c = baseConfig();
			c.layers_stored = model_layers;
			c.model_layers = model_layers;
			c.layer_compute_time = layer_ns;
			lw.Configure(c, 0, (lba_t)(8ull * 1024 * 1024 * 1024 * 1024 / kSectorBytes));
			lw.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
		}
		bool per_layer_ok = true, reads_at_arrival = true, prio_ok = true;
		time_ns_t lw_span = 0;
		for (int i = 0; i < 40 && !lw.Exhausted(); ++i) {
			std::vector<IoOp> ops;
			const time_ns_t t0 = lw.NextArrival();
			lw.NextRequest(t0, ops);
			time_ns_t wmin = INT64_MAX, wmax = INT64_MIN;
			for (const IoOp& o : ops) {
				if (o.kind == OpKind::RESTORE_READ) {
					if (o.time != t0) reads_at_arrival = false;
					if (o.priority != 0) prio_ok = false;
				} else if (o.type == OpType::WRITE) {
					//slice L is ready after layer L runs, i.e. (L+1) layer-times in
					if (o.time != t0 + (time_ns_t)(o.layer + 1) * layer_ns) per_layer_ok = false;
					if (o.priority <= 0) prio_ok = false;
					wmin = std::min(wmin, o.time); wmax = std::max(wmax, o.time);
				}
			}
			if (wmax > wmin) lw_span = std::max(lw_span, wmax - wmin);
		}
		check(reads_at_arrival, "restore reads are submitted at arrival, not deferred");
		check(prio_ok, "reads outrank writes, which is what a priority executor does");
		check(per_layer_ok, "layer-wise: slice L submittable (L+1) layer-times in");
		check(lw_span == (time_ns_t)(model_layers - 1) * layer_ns,
			"layer-wise: the write burst spans the whole forward pass");

		//---- whole-block: nothing until the entire pass finishes ----
		KvWorkload wb;
		{
			auto c = baseConfig();
			c.layers_stored = 1;                 //one object per block
			c.model_layers = model_layers;       //but the model is still 43 deep
			c.layer_compute_time = layer_ns;
			wb.Configure(c, 0, (lba_t)(8ull * 1024 * 1024 * 1024 * 1024 / kSectorBytes));
			wb.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
		}
		bool after_pass = true, wb_simultaneous = true;
		for (int i = 0; i < 40 && !wb.Exhausted(); ++i) {
			std::vector<IoOp> ops;
			const time_ns_t t0 = wb.NextArrival();
			wb.NextRequest(t0, ops);
			for (const IoOp& o : ops) {
				if (o.type != OpType::WRITE) continue;
				if (o.time != t0 + (time_ns_t)model_layers * layer_ns) after_pass = false;
				if (o.time != t0 + (time_ns_t)model_layers * layer_ns) wb_simultaneous = false;
			}
		}
		check(after_pass, "whole-block: no write submittable until the pass completes");
		check(wb_simultaneous, "whole-block: the whole burst lands in one instant");

		//---- layer_compute_time == 0 keeps the pre-stage-6 behaviour ----
		KvWorkload z;
		{
			auto c = baseConfig();
			c.layers_stored = model_layers;
			c.model_layers = model_layers;
			c.layer_compute_time = 0;            //disabled
			z.Configure(c, 0, (lba_t)(8ull * 1024 * 1024 * 1024 * 1024 / kSectorBytes));
			z.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
		}
		bool all_at_arrival = true;
		for (int i = 0; i < 20 && !z.Exhausted(); ++i) {
			std::vector<IoOp> ops;
			const time_ns_t t0 = z.NextArrival();
			z.NextRequest(t0, ops);
			for (const IoOp& o : ops) if (o.time != t0) all_at_arrival = false;
		}
		check(all_at_arrival, "layer-us 0 stamps everything at arrival (back-compatible)");

		/* Volume is untouched: submission timing reshapes the burst, it does not create
		 * or destroy traffic. This is the same invariant the layer-wise test asserts for
		 * operation counts, now for timing. */
		check(lw.GetStats().write_bytes > 0 && wb.GetStats().write_bytes > 0,
			"both modes wrote data");
	}

	/* ---- token-weighted reuse, the quantity a serving stack reports ---- */
	{
		printf("\nTOKEN-WEIGHTED reuse differs from block-weighted, and must\n");
		KvWorkload w;
		auto c = baseConfig();
		w.Configure(c, 0, (lba_t)(8ull * 1024 * 1024 * 1024 * 1024 / kSectorBytes));
		w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
		uint64_t ops = 0;
		runAll(w, ops);
		const auto& s = w.GetStats();

		check(s.input_tokens > 0, "prompt tokens accounted");
		check(s.hit_tokens <= s.input_tokens,
			"hit tokens never exceed prompt tokens (the tail block is partial)");
		check(s.TokenWeightedHitRatio() > 0.0 && s.TokenWeightedHitRatio() < 1.0,
			"token-weighted ratio is a proper fraction");
		/* They measure different things -- device operations against prefill compute
		 * avoided -- so they should NOT coincide. If they ever did, one of them is
		 * probably being computed from the other. */
		check(std::fabs(s.TokenWeightedHitRatio() - s.AchievedHitRatio()) > 1e-6,
			"and it is genuinely a different number from the block-weighted ratio");
	}

	/* ---- write visibility ---- */
	{
		printf("\nWRITE VISIBILITY: a block is not readable when it is submitted\n");
		const lba_t arena = (lba_t)(8ull * 1024 * 1024 * 1024 * 1024 / kSectorBytes);
		auto hits = [&](WriteVisibility vis, time_ns_t lat, int n,
			ArrivalModel am = ArrivalModel::AS_RECORDED) {
			KvWorkload w;
			auto c = baseConfig();
			c.write_visibility = vis;
			c.write_latency = lat;
			w.Configure(c, 0, arena);
			w.LoadTrace(conv, TraceFormat::AUTO, am, 1, 1e-3);
			for (int i = 0; i < n && !w.Exhausted(); ++i) {
				std::vector<IoOp> v;
				w.NextRequest(w.NextArrival(), v);
			}
			return w.GetStats().block_hits;
		};

		const uint64_t immediate = hits(WriteVisibility::IMMEDIATE, 0, 60);
		check(immediate > 0, "IMMEDIATE: blocks readable at once, as before");

		/* A latency long enough to outlast the gap between requests must COST hits: that
		 * is the whole effect, worth 2.75 points of hit ratio in the reference. */
		const uint64_t slow = hits(WriteVisibility::ON_COMPLETION, 5'000'000'000LL, 60);
		check(slow < immediate, "ON_COMPLETION with a long write costs hits");

		/* Short enough to land before the next request should cost nothing -- but that
		 * needs time to ADVANCE between requests, and it does not under AS_RECORDED on a
		 * binned trace. Mooncake's arrivals are 3-second bins, so many consecutive
		 * requests carry an identical timestamp and any positive latency hides a write
		 * from every same-bin request. That is a real interaction between this feature
		 * and the binning, not a bug: studying write visibility on Mooncake requires a
		 * sub-bin arrival model, or the binning manufactures invisibility. */
		const uint64_t fast_binned = hits(WriteVisibility::ON_COMPLETION, 1'000'000LL, 60);
		check(fast_binned < immediate,
			"on a BINNED trace even a fast write costs hits: same-timestamp requests "
			"cannot see each other's writes");

		const uint64_t imm_uniform = hits(WriteVisibility::IMMEDIATE, 0, 60,
			ArrivalModel::BIN_UNIFORM);
		const uint64_t fast_uniform = hits(WriteVisibility::ON_COMPLETION, 1'000'000LL, 60,
			ArrivalModel::BIN_UNIFORM);
		check(fast_uniform == imm_uniform,
			"with a sub-bin arrival model, a write that lands in time costs nothing");

		/* Asking for ON_COMPLETION with no latency and no CompleteWrite() means nothing
		 * ever becomes readable. Zero hits is the right answer -- loud, rather than a
		 * quietly plausible number. The tools refuse this combination outright. */
		check(hits(WriteVisibility::ON_COMPLETION, 0, 40) == 0,
			"no latency and no completion report: nothing readable, so zero hits");

		//CompleteWrite is the closed-loop path: no estimate, the caller reports reality.
		{
			KvWorkload w;
			auto c = baseConfig();
			c.write_visibility = WriteVisibility::ON_COMPLETION;
			c.write_latency = 0;
			w.Configure(c, 0, arena);
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			std::vector<block_id_t> written;
			for (int i = 0; i < 30 && !w.Exhausted(); ++i) {
				std::vector<IoOp> v;
				const time_ns_t t = w.NextArrival();
				w.NextRequest(t, v);
				for (const IoOp& o : v) {
					if (o.type == OpType::WRITE) written.push_back(o.block_id);
				}
				//Report every write as landed immediately, which should recover the
				//IMMEDIATE hit count exactly.
				for (block_id_t b : written) w.CompleteWrite(b, t);
			}
			check(w.GetStats().block_hits > 0,
				"CompleteWrite makes blocks readable without any estimated latency");
		}
	}

	/* ---- POLICY INVARIANTS ----
	 *
	 * No deployed system implements DEPTH_CLUSTER, HASH_PARTITION or SESSION_CLUSTER, so
	 * there is nothing to validate them against and looking for a reference is a category
	 * error: the policies are the experiment, not the model. What CAN be held to account
	 * is whether each policy does the thing it claims. These assertions are what stands in
	 * for validation where no reference can exist, so a policy that silently stopped
	 * separating anything would be caught here rather than in a swept result. */
	{
		printf("\nPOLICY INVARIANTS: does each policy do what it claims?\n");

		struct Placed { block_id_t id; uint32_t depth; session_id_t sess; lba_t lba;
			uint16_t hint; };
		auto collectFrom = [&](LayoutPolicy lay, uint32_t parts, int requests,
			const std::string& trace, uint32_t block_tokens, double tscale) {
			std::vector<Placed> out;
			KvWorkload w;
			auto c = baseConfig();
			c.layout = lay;
			c.partitions = parts;
			c.block_tokens = block_tokens;
			w.Configure(c, 0, (lba_t)(8ull * 1024 * 1024 * 1024 * 1024 / kSectorBytes));
			w.LoadTrace(trace, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, tscale);
			for (int i = 0; i < requests && !w.Exhausted(); ++i) {
				std::vector<IoOp> v;
				w.NextRequest(w.NextArrival(), v);
				for (const IoOp& o : v) {
					if (o.type != OpType::WRITE || o.layer != 0) continue;
					out.push_back({ o.block_id, o.block_depth, o.session_id, o.lba,
						o.placement_hint });
				}
			}
			return out;
		};
		auto collect = [&](LayoutPolicy lay, uint32_t parts, int requests) {
			std::vector<Placed> out;
			KvWorkload w;
			auto c = baseConfig();
			c.layout = lay;
			c.partitions = parts;
			//Large arena: separation must be visible without eviction confusing it.
			w.Configure(c, 0, (lba_t)(8ull * 1024 * 1024 * 1024 * 1024 / kSectorBytes));
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			for (int i = 0; i < requests && !w.Exhausted(); ++i) {
				std::vector<IoOp> v;
				w.NextRequest(w.NextArrival(), v);
				for (const IoOp& o : v) {
					if (o.type != OpType::WRITE || o.layer != 0) continue;
					out.push_back({ o.block_id, o.block_depth, o.session_id, o.lba,
						o.placement_hint });
				}
			}
			return out;
		};

		const lba_t arena = (lba_t)(8ull * 1024 * 1024 * 1024 * 1024 / kSectorBytes);

		/* Every policy, whatever else it does, must keep every block inside the arena.
		 * A policy that ran off the end would corrupt an unrelated region of a real
		 * device rather than merely measuring badly. */
		bool in_bounds = true;
		for (auto lay : { LayoutPolicy::LOG_ARENA, LayoutPolicy::HASH_PARTITION,
			LayoutPolicy::DEPTH_CLUSTER, LayoutPolicy::SESSION_CLUSTER,
			LayoutPolicy::LAYER_COPLACE }) {
			for (const auto& p : collect(lay, 16, 25)) {
				if (p.lba >= arena) in_bounds = false;
			}
		}
		check(in_bounds, "every policy keeps every block inside the arena");

		//DEPTH_CLUSTER claims to separate BY PREFIX DEPTH. Same depth -> same region.
		{
			const auto v = collect(LayoutPolicy::DEPTH_CLUSTER, 16, 40);
			std::unordered_map<uint32_t, uint16_t> depth_hint;
			bool consistent = true, separates = false;
			for (const auto& p : v) {
				const uint32_t d = std::min<uint32_t>(p.depth, 15);
				auto it = depth_hint.find(d);
				if (it == depth_hint.end()) depth_hint[d] = p.hint;
				else if (it->second != p.hint) consistent = false;
			}
			for (const auto& a : depth_hint) {
				for (const auto& b : depth_hint) {
					if (a.first != b.first && a.second != b.second) separates = true;
				}
			}
			check(consistent, "DEPTH_CLUSTER: one region per prefix depth, without exception");
			check(separates, "and different depths really do land in different regions");
		}

		//SESSION_CLUSTER claims to keep a conversation together. Same session -> same region.
		{
			const auto v = sess_trace.empty()
				? collect(LayoutPolicy::SESSION_CLUSTER, 16, 40)
				: collectFrom(LayoutPolicy::SESSION_CLUSTER, 16, 40, sess_trace, 16, 1.0);
			std::unordered_map<session_id_t, uint16_t> sess_hint;
			bool consistent = true;
			size_t attributed = 0;
			for (const auto& p : v) {
				if (p.sess < 0) continue;      //Mooncake identifies no sessions
				++attributed;
				auto it = sess_hint.find(p.sess);
				if (it == sess_hint.end()) sess_hint[p.sess] = p.hint;
				else if (it->second != p.hint) consistent = false;
			}
			check(consistent, "SESSION_CLUSTER: a session's blocks never split across regions");
			/* Mooncake carries no session ids, so this trace cannot exercise the policy.
			 * Saying so is the point: a vacuous pass would look identical to a real one. */
			check(attributed > 0,
				"and the assertion is NOT vacuous -- the trace identifies sessions");
			printf("       (%zu session-attributed writes, %zu distinct sessions)\n",
				attributed, sess_hint.size());
		}

		//LAYER_COPLACE claims a chunk's layer slices are contiguous and co-evicted.
		{
			KvWorkload w;
			auto c = baseConfig();
			c.layout = LayoutPolicy::LAYER_COPLACE;
			c.partitions = 16;
			c.layers_stored = 8;
			w.Configure(c, 0, arena);
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			std::unordered_map<block_id_t, std::pair<lba_t, lba_t>> extent;
			std::unordered_map<block_id_t, uint16_t> hint;
			bool one_region = true;
			for (int i = 0; i < 25 && !w.Exhausted(); ++i) {
				std::vector<IoOp> v;
				w.NextRequest(w.NextArrival(), v);
				for (const IoOp& o : v) {
					if (o.type != OpType::WRITE) continue;
					auto& e = extent[o.block_id];
					if (e.second == 0) e = { o.lba, o.lba + o.sectors };
					else { e.first = std::min(e.first, o.lba);
						e.second = std::max(e.second, (lba_t)(o.lba + o.sectors)); }
					auto h = hint.find(o.block_id);
					if (h == hint.end()) hint[o.block_id] = o.placement_hint;
					else if (h->second != o.placement_hint) one_region = false;
				}
			}
			//A chunk's slices must occupy ONE run, not several: the measured filesystem
			//spread a chunk's 43 layers over 285 GB at p90, which is what this rules out.
			bool contiguous = true;
			const uint64_t block_bytes = (uint64_t)c.block_tokens * c.kv_bytes_per_token;
			const lba_t want = (lba_t)((block_bytes + kSectorBytes - 1) / kSectorBytes);
			for (const auto& kv : extent) {
				if (kv.second.second - kv.second.first > want) contiguous = false;
			}
			check(one_region, "LAYER_COPLACE: all of a chunk's layer slices in one region");
			check(contiguous, "and contiguous -- one run, not several");

			/* NEGATIVE CONTROL, and it FAILS the policy rather than the code.
			 *
			 * The two assertions above are VACUOUS. emitWrites calls Allocate ONCE per
			 * block (src/workload.cpp:486) and then carves the layer slices as logical
			 * offsets INSIDE that one extent, so every layer of a chunk is co-located and
			 * contiguous under every policy, LOG_ARENA included. A test that cannot fail
			 * is worse than no test: it reads as validation of a mechanism nothing
			 * implements.
			 *
			 * So run the same checks under LOG_ARENA. If they pass there too -- they do --
			 * then LAYER_COPLACE is not what co-places layers, and what the flag actually
			 * does is round-robin whole blocks across regions by cohort. */
			KvWorkload wl;
			auto cl = c;
			cl.layout = LayoutPolicy::LOG_ARENA;
			wl.Configure(cl, 0, (lba_t)(8ull * kTiB / kSectorBytes));
			wl.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 4242, 1e-3);
			std::map<block_id_t, std::pair<lba_t, lba_t>> le;
			std::unordered_map<block_id_t, uint16_t> lh;
			bool log_one_region = true;
			for (int i = 0; i < 25 && !wl.Exhausted(); ++i) {
				std::vector<IoOp> v;
				wl.NextRequest(wl.NextArrival(), v);
				for (const IoOp& o : v) {
					if (o.type != OpType::WRITE) continue;
					auto& e = le[o.block_id];
					if (e.second == 0) e = { o.lba, o.lba + o.sectors };
					else { e.first = std::min(e.first, o.lba);
						e.second = std::max(e.second, (lba_t)(o.lba + o.sectors)); }
					auto h = lh.find(o.block_id);
					if (h == lh.end()) lh[o.block_id] = o.placement_hint;
					else if (h->second != o.placement_hint) log_one_region = false;
				}
			}
			bool log_contiguous = true;
			for (const auto& kv : le) {
				if (kv.second.second - kv.second.first > want) log_contiguous = false;
			}
			printf("    LOG_ARENA under the same checks: one_region=%d contiguous=%d\n",
				(int)log_one_region, (int)log_contiguous);
			check(log_one_region && log_contiguous,
				"...and LOG_ARENA satisfies BOTH, so those two assertions prove nothing "
				"about LAYER_COPLACE -- layer co-placement is unconditional, not a policy");
		}

		//HASH_PARTITION is the null hypothesis: it must SPREAD, or it proves nothing.
		{
			const auto v = collect(LayoutPolicy::HASH_PARTITION, 16, 40);
			std::unordered_map<uint16_t, uint32_t> per;
			for (const auto& p : v) per[p.hint]++;
			check(per.size() >= 8,
				"HASH_PARTITION: spreads across regions, so it is a real null hypothesis");
		}

		//LOG_ARENA is the degenerate one-region case, and must stay that way.
		{
			const auto v = collect(LayoutPolicy::LOG_ARENA, 16, 25);
			std::unordered_map<uint16_t, uint32_t> per;
			for (const auto& p : v) per[p.hint]++;
			check(per.size() == 1, "LOG_ARENA: one region regardless of --partitions");
		}
	}

	/* ---- extent fragmentation ---- */
	{
		printf("\nFRAGMENTATION: a chunk is not always one contiguous extent\n");
		auto run = [&](double f2, double f3, sectors_t max_io,
			uint64_t& ops, uint64_t& bytes, uint64_t& hits) {
			KvWorkload w;
			auto c = baseConfig();
			c.frag_two_extents = f2;
			c.frag_three_extents = f3;
			c.max_sectors_per_io = max_io;
			w.Configure(c, 0, (lba_t)(8ull * 1024 * 1024 * 1024 / kSectorBytes));
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			ops = 0; bytes = 0;
			for (int i = 0; i < 60 && !w.Exhausted(); ++i) {
				std::vector<IoOp> v;
				w.NextRequest(w.NextArrival(), v);
				for (const IoOp& o : v) {
					if (o.type == OpType::DEALLOCATE) continue;
					++ops; bytes += (uint64_t)o.sectors * kSectorBytes;
				}
			}
			hits = w.GetStats().block_hits;
		};

		uint64_t o_off, b_off, h_off, o_on, b_on, h_on;
		//One op per chunk, so the extent count IS the op count.
		run(0.0, 0.0, kMaxSectorsPerCommand, o_off, b_off, h_off);
		run(0.148, 0.036, kMaxSectorsPerCommand, o_on, b_on, h_on);
		const double ratio = (double)o_on / (double)o_off;
		check(ratio > 1.15 && ratio < 1.30,
			"measured 1.22 extents/chunk reproduces as ~22% more operations");
		/* The load-bearing invariant: fragmentation RESHAPES traffic, it does not create
		 * it. Pieces must sum to the footprint. */
		check(b_on == b_off, "and total bytes are unchanged -- pieces sum to the footprint");
		check(h_on == h_off, "and the reuse is unchanged");

		/* With the NVMe transfer ceiling already splitting a 49,536-sector chunk into 25
		 * operations, fragmenting it moves boundaries rather than adding operations. The
		 * 22% applies only where a chunk is one operation, which is worth pinning because
		 * I first claimed it unconditionally. */
		uint64_t o_off2, b_off2, h2, o_on2, b_on2, h3;
		run(0.0, 0.0, 2048, o_off2, b_off2, h2);
		run(0.148, 0.036, 2048, o_on2, b_on2, h3);
		const double ratio2 = (double)o_on2 / (double)o_off2;
		check(ratio2 < 1.05,
			"but under the transfer ceiling it barely changes the op COUNT");
		check(b_on2 == b_off2, "bytes still unchanged there");

		//Determinism: the engine's replay guarantee has to cover the fragmentation draw.
		uint64_t oa, ba, ha, ob, bb, hb;
		run(0.148, 0.036, kMaxSectorsPerCommand, oa, ba, ha);
		run(0.148, 0.036, kMaxSectorsPerCommand, ob, bb, hb);
		check(oa == ob && ba == bb, "seeded, so two runs are identical");
	}

	/* ---- stage 4: the host-memory tier ---- */
	{
		printf("\nSTAGE 4: the host-memory tier absorbs reads and only reads\n");
		const uint64_t big = 64ull * 1000 * 1000 * 1000;   //no allocator pressure

		auto run = [&](uint64_t tier_bytes, KvWorkload::Stats& out, uint64_t& reads) {
			KvWorkload w;
			auto c = baseConfig();
			c.cpu_tier_bytes = tier_bytes;
			w.Configure(c, 0, (lba_t)(8ull * 1024 * 1024 * 1024 * 1024 / kSectorBytes));
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			reads = 0;
			for (int i = 0; i < 60 && !w.Exhausted(); ++i) {
				std::vector<IoOp> ops;
				w.NextRequest(w.NextArrival(), ops);
				for (const IoOp& o : ops) if (o.kind == OpKind::RESTORE_READ) ++reads;
			}
			out = w.GetStats();
		};

		KvWorkload::Stats none{}, small{}, large{};
		uint64_t r_none = 0, r_small = 0, r_large = 0;
		run(0, none, r_none);                       //tier disabled
		run(200ull * 1000 * 1000, small, r_small);  //deliberately tight
		run(big, large, r_large);

		check(none.cpu_tier_hits == 0 && r_none > 0,
			"tier disabled: every hit reaches the device, as before stage 4");
		check(r_large == 0 && large.cpu_tier_hits > 0,
			"large tier: every prefix hit served from memory, no device read");
		check(r_small > 0 && r_small < r_none,
			"tight tier: absorbs some reads but not all");
		check(small.cpu_tier_evictions > 0, "tight tier evicts");
		check(large.cpu_tier_bytes_resident <= big, "tier never exceeds its budget");

		/* The load-bearing one. A tier cannot change how much REUSE there is, only where
		 * it is served from -- and it cannot change write volume at all, because LMCache
		 * puts to every backend. If either moved, the tier would be inventing or
		 * destroying traffic. */
		check(none.block_hits == large.block_hits && none.block_hits == small.block_hits,
			"tier size does not change the number of prefix hits");
		check(none.write_bytes == large.write_bytes && none.write_bytes == small.write_bytes,
			"tier size does not change device WRITE volume (put is write-through)");
		check(large.read_bytes < none.read_bytes,
			"but it does reduce device READ volume");

		//The declared bound: flagged as optimistic exactly when chunks are large.
		{
			KvWorkload w;
			auto c = baseConfig();
			c.cpu_tier_bytes = 5ull * 1000 * 1000 * 1000;   //5 GB, 24 MiB chunks
			w.Configure(c, 0, (lba_t)(8ull * 1024 * 1024 * 1024 * 1024 / kSectorBytes));
			check(w.CpuTierChunkCapacity() == 197, "5 GB holds 197 chunks of 24.19 MiB");
			check(w.CpuTierModelIsOptimistic(),
				"and the model declares itself optimistic there, as LMCache measured 25.6%");
		}
	}


	// ---- block identity: LMCache keys a prefix path, not content ----
	{
		/* Two requests whose LAST block is the same content reached by a different
		 * prefix. LMCache chains each chunk's hash onto the prefix before it, so it
		 * stores that block twice; content addressing stores it once. This is the whole
		 * of qwen_traceA's 2.88% distinct-block gap, where 5,629 blocks have more than
		 * one prefix. */
		const std::string shared = "./.test_identity_shared.jsonl";
		{
			std::ofstream f(shared);
			f << R"({"timestamp":0,"input_length":1536,"output_length":1,"hash_ids":[1,2,9]})" << "\n";
			f << R"({"timestamp":1,"input_length":1536,"output_length":1,"hash_ids":[3,4,9]})" << "\n";
		}
		/* Control: every block reachable by exactly ONE prefix. The two schemes must
		 * agree here, or the change is not a refinement of identity but a different
		 * model. Three of the four validation traces are of this shape. */
		const std::string unique = "./.test_identity_unique.jsonl";
		{
			std::ofstream f(unique);
			f << R"({"timestamp":0,"input_length":1536,"output_length":1,"hash_ids":[1,2,3]})" << "\n";
			f << R"({"timestamp":1,"input_length":1536,"output_length":1,"hash_ids":[1,2,4]})" << "\n";
		}

		auto storedBlocks = [&](const std::string& path, BlockIdentity id) -> uint64_t {
			KvWorkload w;
			auto c = baseConfig();
			c.block_identity = id;
			w.Configure(c, 0, (lba_t)(1ull * kTiB / kSectorBytes));
			w.LoadTrace(path, TraceFormat::MOONCAKE, ArrivalModel::AS_RECORDED, 4242, 1e-3);
			uint64_t ops = 0;
			runAll(w, ops);
			return w.GetStats().block_writes;
		};

		const uint64_t sh_chain = storedBlocks(shared, BlockIdentity::PREFIX_CHAIN);
		const uint64_t sh_content = storedBlocks(shared, BlockIdentity::CONTENT);
		const uint64_t un_chain = storedBlocks(unique, BlockIdentity::PREFIX_CHAIN);
		const uint64_t un_content = storedBlocks(unique, BlockIdentity::CONTENT);

		printf("    shared-suffix: chain %llu vs content %llu   "
			"prefix-unique: chain %llu vs content %llu\n",
			(unsigned long long)sh_chain, (unsigned long long)sh_content,
			(unsigned long long)un_chain, (unsigned long long)un_content);

		check(sh_content == 5, "content addressing stores the shared block ONCE");
		check(sh_chain == 6, "prefix chaining stores it under each prefix, as LMCache does");
		check(sh_chain == sh_content + 1, "and the difference is exactly the shared block");
		check(un_chain == un_content,
			"where every block has one prefix the two identities AGREE -- the constraint "
			"the three exact traces impose");
		check(un_chain == 4, "and both store 4 blocks there");

		std::remove(shared.c_str());
		std::remove(unique.c_str());
	}

	/* ---- stage 6: the dispatcher, the executor width, and the same-bin race ----
	 *
	 * The Mooncake over-hit was seven and 46 chunks, every one of them a shared root block
	 * written by one request and looked up by the next request in the SAME 3 s bin while
	 * the 25 MB write was still in flight. Reproducing that needs three things to be
	 * right at once: writes become readable when they land, not when they are asked for;
	 * the executor that lands them is 4 wide; and the requests in a bin are dispatched
	 * one after another, each paying for its puts. These pin all three on a synthetic
	 * trace where the answer is known. */
	{
		printf("\nSTAGE 6: dispatcher, executor width, and the same-bin race\n");
		{
			KvWorkload::Config d;
			check(d.write_visibility == WriteVisibility::ON_COMPLETION,
				"library default is ON_COMPLETION: a chunk is readable when its write lands");
			check(d.io_threads == 4, "library default executor width is 4, LMCache's disk_io_threads");
		}
		//A and B share one bin (identical timestamp); C arrives a second later.
		const std::string race = "./.test_dispatch_race.jsonl";
		{
			std::ofstream f(race);
			f << R"({"timestamp":0,"input_length":1536,"output_length":1,"hash_ids":[1,2,3]})" << "\n";
			f << R"({"timestamp":0,"input_length":1536,"output_length":1,"hash_ids":[1,2,3]})" << "\n";
			f << R"({"timestamp":1000,"input_length":1536,"output_length":1,"hash_ids":[1,2,3]})" << "\n";
		}
		//A fills a three-block cache; B, ten seconds later, must evict one block per put.
		const std::string churn = "./.test_dispatch_churn.jsonl";
		{
			std::ofstream f(churn);
			f << R"({"timestamp":0,"input_length":1536,"output_length":1,"hash_ids":[1,2,3]})" << "\n";
			f << R"({"timestamp":10000,"input_length":1536,"output_length":1,"hash_ids":[4,5,6]})" << "\n";
		}
		const uint64_t block_bytes = 512ull * kDsv4BytesPerToken;     //25,362,432, 4 KiB-aligned
		const double svc_10ms_mbps = (double)block_bytes / 10e3;     //service = 10 ms per block
		struct Out { uint64_t hits, writes, skipped; double queue_max_us; std::vector<IoOp> ops; };
		auto run = [&](const std::string& path, WriteVisibility vis, uint32_t threads,
			double bw_mbps, time_ns_t req_ns, time_ns_t put_ns, time_ns_t unlink_ns,
			uint64_t retain_bytes) {
			KvWorkload w;
			auto c = baseConfig();
			c.write_visibility = vis;
			c.io_threads = threads;
			c.svc_overhead_ns = 0;
			c.svc_bandwidth_mbps = bw_mbps;
			c.dispatch_request_ns = req_ns;
			c.dispatch_put_ns = put_ns;
			c.unlink_overhead_ns = unlink_ns;    //flat per unlink; bandwidth term off
			c.unlink_bandwidth_mbps = 0.0;
			c.eviction = EvictionPolicy::LRU;
			c.retention_bytes = retain_bytes;
			c.reuse_freed_space = true;
			w.Configure(c, 0, (lba_t)(1ull * kTiB / kSectorBytes));
			w.LoadTrace(path, TraceFormat::MOONCAKE, ArrivalModel::AS_RECORDED, 1, 1e-3);
			Out o{};
			while (!w.Exhausted()) w.NextRequest(w.NextArrival(), o.ops);
			o.hits = w.GetStats().block_hits;
			o.writes = w.GetStats().block_writes;
			o.skipped = w.GetStats().rewrites_skipped;
			o.queue_max_us = w.GetIssueStats().queue_max_us;
			return o;
		};
		const time_ns_t ms = 1'000'000;

		//The race itself: the dispatcher off, so B looks up at the same instant A asked.
		{
			const Out o = run(race, WriteVisibility::ON_COMPLETION, 4, svc_10ms_mbps, 0, 0, 0, 0);
			check(o.hits == 3, "same-bin request misses writes still in flight; the later one hits");
			check(o.writes == 3 && o.skipped == 3,
				"its re-puts are deduplicated, not written -- LMCache's early return");
			const Out imm = run(race, WriteVisibility::IMMEDIATE, 4, svc_10ms_mbps, 0, 0, 0, 0);
			check(imm.hits == 6, "IMMEDIATE (the old model) hits all six: this is the Mooncake over-hit");
		}
		//The executor width decides WHEN the writes land, and the dispatcher WHEN B looks.
		{
			//One worker: A's three writes land 10, 20, 30 ms in. B looks at 15 ms: root only.
			const Out one = run(race, WriteVisibility::ON_COMPLETION, 1, svc_10ms_mbps, 15 * ms, 0, 0, 0);
			check(one.hits == 4, "one worker: a 15 ms-late lookup sees the root landed and nothing deeper");
			check(std::fabs(one.queue_max_us - 20'000.0) < 1.0,
				"and the third write queued 20 ms behind two 10 ms services");
			//Four workers: all three land at 10 ms, so the same lookup sees all of them.
			const Out four = run(race, WriteVisibility::ON_COMPLETION, 4, svc_10ms_mbps, 15 * ms, 0, 0, 0);
			check(four.hits == 6, "four workers: the same 15 ms-late lookup sees all three");
			check(four.queue_max_us < 1.0, "and nothing queued");
			//Too early for either: back to the miss.
			const Out early = run(race, WriteVisibility::ON_COMPLETION, 4, svc_10ms_mbps, 5 * ms, 0, 0, 0);
			check(early.hits == 3, "a 5 ms-late lookup still misses a 10 ms write");
		}
		//Timestamps: the dispatcher serialises a request's asks and same-bin requests.
		{
			const Out off = run(race, WriteVisibility::IMMEDIATE, 4, 0.0, 0, 0, 0, 0);
			bool one_instant = true;
			for (const IoOp& o : off.ops) if (o.request_id == 0 && o.time != 0) one_instant = false;
			check(one_instant, "dispatcher off: a request's whole write set shares one timestamp, as before");

			const Out on = run(race, WriteVisibility::IMMEDIATE, 4, 0.0, 0, 1 * ms, 0, 0);
			std::vector<time_ns_t> a_writes, b_reads, c_reads;
			for (const IoOp& o : on.ops) {
				if (o.type == OpType::WRITE && o.request_id == 0 && o.layer == 0) a_writes.push_back(o.time);
				if (o.kind == OpKind::RESTORE_READ && o.request_id == 1) b_reads.push_back(o.time);
				if (o.kind == OpKind::RESTORE_READ && o.request_id == 2) c_reads.push_back(o.time);
			}
			std::sort(a_writes.begin(), a_writes.end());
			a_writes.erase(std::unique(a_writes.begin(), a_writes.end()), a_writes.end());
			check(a_writes.size() == 3 && a_writes[0] == 0 && a_writes[1] == 1 * ms && a_writes[2] == 2 * ms,
				"dispatcher on: A's three chunks are asked for 1 ms apart, the split commands of a chunk together");
			bool b_after_a = !b_reads.empty();
			for (time_ns_t t : b_reads) if (t != 3 * ms) b_after_a = false;
			check(b_after_a, "B, same bin, is looked up only when A's dispatch is done (3 ms), not at 0");
			bool c_at_arrival = !c_reads.empty();
			for (time_ns_t t : c_reads) if (t != 1000 * ms) c_at_arrival = false;
			check(c_at_arrival, "C, a second later, is looked up at its own arrival: the dispatcher was idle");
			/* Reads cost the dispatcher the READ model, not the write model: a 25 MB restore
			 * out of the page cache is ~1.4 ms in the reference where its write is 7 ms. */
			{
				KvWorkload w;
				auto c = baseConfig();
				c.svc_overhead_ns = 0; c.svc_bandwidth_mbps = svc_10ms_mbps;   //writes: 10 ms
				c.read_svc_overhead_ns = 0;
				c.read_svc_bandwidth_mbps = svc_10ms_mbps * 5.0;                //reads: 2 ms
				w.Configure(c, 0, (lba_t)(1ull * kTiB / kSectorBytes));
				w.LoadTrace(race, TraceFormat::MOONCAKE, ArrivalModel::AS_RECORDED, 1, 1e-3);
				std::vector<IoOp> v;
				while (!w.Exhausted()) w.NextRequest(w.NextArrival(), v);
				std::vector<time_ns_t> r;
				for (const IoOp& o : v) if (o.kind == OpKind::RESTORE_READ && o.request_id == 2) r.push_back(o.time);
				std::sort(r.begin(), r.end());
				r.erase(std::unique(r.begin(), r.end()), r.end());
				check(r.size() == 3 && r[1] - r[0] == 2 * ms && r[2] - r[1] == 2 * ms,
					"blocking reads advance the dispatcher by the READ service (2 ms), not the write's (10 ms)");
			}
		}
		//The unlink: a put that evicts costs the caller more than one that does not.
		{
			auto write_times = [](const Out& o, uint64_t rid) {
				std::vector<time_ns_t> t;
				for (const IoOp& op : o.ops)
					if (op.type == OpType::WRITE && op.request_id == rid && op.layer == 0) t.push_back(op.time);
				std::sort(t.begin(), t.end());
				t.erase(std::unique(t.begin(), t.end()), t.end());
				return t;
			};
			const Out u = run(churn, WriteVisibility::IMMEDIATE, 4, 0.0, 0, 1 * ms, 2 * ms, 3 * block_bytes);
			const auto a = write_times(u, 0), b = write_times(u, 1);
			check(a.size() == 3 && a[1] - a[0] == 1 * ms && a[2] - a[1] == 1 * ms,
				"while the cache fills, consecutive puts are one put-cost apart");
			check(b.size() == 3 && b[1] - b[0] == 3 * ms && b[2] - b[1] == 3 * ms,
				"once every put evicts, each is put-cost + one unlink apart (the reference's 56 -> 2,523 us)");
			check(u.writes == 6, "and the write count is unchanged: the dispatcher shifts time, never traffic");
			//Negative control: with the unlink cost zero, evicting and non-evicting puts look alike.
			const Out z = run(churn, WriteVisibility::IMMEDIATE, 4, 0.0, 0, 1 * ms, 0, 3 * block_bytes);
			const auto bz = write_times(z, 1);
			check(bz.size() == 3 && bz[1] - bz[0] == 1 * ms && bz[2] - bz[1] == 1 * ms,
				"negative control: unlink cost 0 makes the evicting request's gaps equal the filling one's");
		}
		std::remove(race.c_str());
		std::remove(churn.c_str());
	}

	/* ---- stage 5 under the ext4 model: the filesystem places, the workload does not move ---- */
	{
		printf("\nEXT4 MODEL: placement from the filesystem's rules, workload untouched\n");
		auto run = [&](FsModel fm, uint32_t block_tokens, std::vector<IoOp>& ops) {
			KvWorkload w;
			auto c = baseConfig();
			c.block_tokens = block_tokens;
			c.alloc_granularity = 4096;
			c.eviction = EvictionPolicy::LRU;
			c.retention_bytes = 8ull * 1000 * 1000 * 1000;   //8 GB cap: evictions happen
			c.reuse_freed_space = true;   //the validated raw-arena configuration; without it the arena wraps
			c.fs_model = fm;
			w.Configure(c, 0, (lba_t)(80ull * 1000 * 1000 * 1000 / kSectorBytes));  //an 80 GB arena
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			for (int i = 0; i < 300 && !w.Exhausted(); ++i) w.NextRequest(w.NextArrival(), ops);
			return w.GetStats();
		};
		std::vector<IoOp> a, b;
		const auto sa = run(FsModel::NONE, 512, a);
		const auto sb = run(FsModel::EXT4, 512, b);
		check(sa.block_hits == sb.block_hits && sa.block_writes == sb.block_writes
			&& sa.blocks_evicted == sb.blocks_evicted && sa.read_bytes == sb.read_bytes
			&& sa.write_bytes == sb.write_bytes,
			"the ext4 model changes WHERE chunks land and nothing else: hits, writes, evictions, bytes identical");
		bool inside = true, aligned = true; uint64_t multi = 0;
		std::map<std::pair<uint64_t, uint64_t>, std::set<lba_t>> starts;   //(req, block) -> distinct op starts
		for (const IoOp& o : b) {
			if (o.type == OpType::DEALLOCATE) continue;
			if ((uint64_t)o.lba + o.sectors > 80ull * 1000 * 1000 * 1000 / kSectorBytes) inside = false;
			if (o.lba % 8 != 0) aligned = false;
			if (o.type == OpType::WRITE) starts[{ o.request_id, o.block_id }].insert(o.lba);
		}
		check(inside, "every op lands inside the modelled filesystem");
		check(aligned, "every op starts on a 4 KiB filesystem block");
		//a 24 MiB chunk is 49 device commands; a split file shows as a run of starts with one gap
		for (const auto& kv : starts) {
			std::vector<lba_t> v(kv.second.begin(), kv.second.end());
			int gaps = 0;
			for (size_t i = 1; i < v.size(); ++i) if (v[i] != v[i - 1] + 1024 && v[i] != v[i - 1] + (6192 * 8 - 48 * 1024)) ++gaps;
			if (gaps) ++multi;
		}
		check(sb.block_writes > 0 && multi > 0,
			"some 24 MiB chunks land in two extents (the 6,144 + 48 split), as the probe found");
		check(sb.write_bytes == sa.write_bytes, "and the split moves bytes, it never creates them");
	}


	// ---- item 5: the logical KV stream agrees with the engine's own counters ----
	{
		/* Every KvEvent kind has a counter it must equal, so the stream cannot drift from
		 * the statistics the comparisons use. Recorded off, the stream is empty and the
		 * ops are the same -- the hot path must not depend on the flag. */
		auto run = [&](bool record, uint64_t& ops, std::vector<KvEvent>& ev) -> KvWorkload::Stats {
			KvWorkload w;
			auto c = baseConfig();
			c.eviction = EvictionPolicy::LRU;
			c.retention_bytes = 8ull * kGiB;
			c.record_kv_events = record;
			w.Configure(c, 0, (lba_t)(1ull * kTiB / kSectorBytes));
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 4242, 1e-3);
			std::vector<IoOp> o; ops = 0;
			while (!w.Exhausted()) { o.clear(); w.NextRequest(w.NextArrival(), o); ops += o.size(); }
			w.TakeKvEvents(ev);
			return w.GetStats();
		};
		uint64_t ops_on = 0, ops_off = 0; std::vector<KvEvent> ev, none;
		const auto st = run(true, ops_on, ev);
		run(false, ops_off, none);
		std::map<KvOp, uint64_t> n;
		uint64_t evict_disk = 0;
		for (const auto& e : ev) { n[e.op]++; if (e.op == KvOp::EVICT && e.src == KvTier::DISK) ++evict_disk; }
		printf("    kv events: %zu total; LOOKUP %llu GET %llu PUT %llu PUT_SKIPPED %llu EVICT %llu\n",
			ev.size(), (unsigned long long)n[KvOp::LOOKUP], (unsigned long long)n[KvOp::GET],
			(unsigned long long)n[KvOp::PUT], (unsigned long long)n[KvOp::PUT_SKIPPED],
			(unsigned long long)n[KvOp::EVICT]);
		check(n[KvOp::LOOKUP] == st.requests_replayed, "one LOOKUP per request");
		check(n[KvOp::GET] == st.block_hits, "GET count == block hits");
		check(n[KvOp::PUT] == st.block_writes, "PUT count == block writes");
		check(n[KvOp::PUT_SKIPPED] == st.rewrites_skipped, "PUT_SKIPPED count == rewrites skipped");
		check(evict_disk == st.blocks_evicted, "EVICT(DISK) count == blocks evicted");
		check(n[KvOp::DECODE_PUT] == 0, "no DECODE_PUT with save_decode_cache off");
		check(none.empty() && ops_on == ops_off, "recording off: no events, identical op count");
		bool src_ok = true;
		for (const auto& e : ev) if (e.op == KvOp::GET && e.src != KvTier::DISK) src_ok = false;
		check(src_ok, "with no memory tiers every GET is served from DISK");
	}

	// ---- item 14: the GPU tier absorbs reads and never writes ----
	{
		auto run = [&](uint64_t gpu_bytes) -> KvWorkload::Stats {
			KvWorkload w;
			auto c = baseConfig();
			c.gpu_tier_bytes = gpu_bytes;
			w.Configure(c, 0, (lba_t)(8ull * kTiB / kSectorBytes));
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 4242, 1e-3);
			uint64_t ops = 0; runAll(w, ops);
			return w.GetStats();
		};
		const auto off = run(0);
		const auto big = run(1ull << 50);                       //holds everything
		const auto one = run(512ull * kDsv4BytesPerToken);      //exactly one chunk
		printf("    gpu tier: off reads %llu / writes %llu; unbounded reads %llu gpu hits %llu; "
			"one-chunk reads %llu gpu hits %llu\n",
			(unsigned long long)off.read_ops, (unsigned long long)off.write_ops,
			(unsigned long long)big.read_ops, (unsigned long long)big.gpu_tier_hits,
			(unsigned long long)one.read_ops, (unsigned long long)one.gpu_tier_hits);
		check(big.block_hits == off.block_hits, "the tier changes WHERE a hit is served, not whether");
		check(big.gpu_tier_hits == off.block_hits && big.read_ops == 0,
			"an unbounded GPU tier serves every prefix hit itself: zero device reads");
		check(big.write_ops == off.write_ops && big.block_writes == off.block_writes,
			"and absorbs NO writes: the connector stores everything it computes");
		check(one.gpu_tier_hits < off.block_hits && one.read_ops > 0 && one.read_ops < off.read_ops,
			"negative control: a one-chunk tier absorbs some reads but not all");
		check(one.gpu_tier_evictions > 0, "a one-chunk tier evicts");
	}

	// ---- item 16: the DECODE_WRITE producer ----
	{
		/* A two-turn conversation in the Mooncake schema. Turn A: 1,000 input tokens, two
		 * blocks, the second a 488-token tail (not stored), 600 output tokens. Turn B, ten
		 * seconds later: A's 1,600 tokens as input -- four blocks, the last a 64-token
		 * tail. The tail of A has its OWN id (2): the trace's ids are prefix hashes of the
		 * tokens covered, and a partial block hashes differently from the full one, which
		 * is what V0's bijection verifies on the real traces. So B's block at depth 1 is
		 * id 3, not 2.
		 *
		 * With save_decode_cache off, B hits block 1 and writes blocks 3 and 4. With it on,
		 * A's decode completes chunk 1 at output token 24 and chunk 2 at token 536; both
		 * are keyed by lookahead to B's ids, so B hits all three and writes nothing. */
		const std::string two = "./.test_decode_two_turns.jsonl";
		{
			std::ofstream f(two);
			f << R"({"timestamp":0,"input_length":1000,"output_length":600,"hash_ids":[1,2]})" << "\n";
			f << R"({"timestamp":10000,"input_length":1600,"output_length":10,"hash_ids":[1,3,4,5]})" << "\n";
		}
		auto run = [&](bool decode, std::vector<IoOp>& all, std::vector<time_ns_t>& event_times) -> KvWorkload::Stats {
			KvWorkload w;
			auto c = baseConfig();
			c.save_decode_cache = decode;
			c.tpot_ns = 10'000'000;          //10 ms per output token
			c.decode_start_ns = 0;
			w.Configure(c, 0, (lba_t)(1ull * kTiB / kSectorBytes));
			w.LoadTrace(two, TraceFormat::MOONCAKE, ArrivalModel::AS_RECORDED, 4242, 1e-3);
			std::vector<IoOp> o;
			while (!w.Exhausted() || w.HasPendingDecode()) {
				event_times.push_back(w.NextEventTime());
				o.clear(); w.NextEvent(o);
				all.insert(all.end(), o.begin(), o.end());
			}
			return w.GetStats();
		};
		std::vector<IoOp> off_ops, on_ops; std::vector<time_ns_t> off_t, on_t;
		const auto off = run(false, off_ops, off_t);
		const auto on = run(true, on_ops, on_t);
		auto count = [](const std::vector<IoOp>& v, OpKind k) {
			uint64_t n = 0; for (const auto& o : v) if (o.kind == k) ++n; return n; };
		printf("    decode off: hits %llu writes %llu | on: hits %llu writes %llu, decode puts %llu "
			"(lookahead %llu, synthesised %llu), read back %llu\n",
			(unsigned long long)off.block_hits, (unsigned long long)off.block_writes,
			(unsigned long long)on.block_hits, (unsigned long long)on.block_writes,
			(unsigned long long)on.decode_blocks_written, (unsigned long long)on.decode_blocks_looked_ahead,
			(unsigned long long)on.decode_blocks_synthesised, (unsigned long long)on.decode_blocks_read_back);
		check(off.block_hits == 1 && off.block_writes == 3 && count(off_ops, OpKind::DECODE_WRITE) == 0,
			"decode off: B hits block 1, writes 3 and 4 (plus A's block 1); no DECODE_WRITE");
		check(on.decode_blocks_written == 2 && on.decode_blocks_looked_ahead == 2,
			"decode on: A produces two decode puts, both keyed from B by lookahead");
		check(on.block_hits == 3 && on.block_writes == 3 && on.decode_blocks_read_back == 2,
			"B then hits all three blocks and writes nothing new: the decode puts were read back");
		{
			//Op counts, so divide by the per-block split: two decode blocks moved over.
			const uint64_t dec = count(on_ops, OpKind::DECODE_WRITE);
			check(dec > 0 && dec % 2 == 0
				&& count(on_ops, OpKind::PREFILL_WRITE) + dec == count(off_ops, OpKind::PREFILL_WRITE),
				"the two blocks moved from PREFILL_WRITE to DECODE_WRITE, none were invented");
		}
		//Timing: chunk 1 completes 24 tokens in (240 ms), chunk 2 at 536 tokens (5,360 ms).
		time_ns_t t1 = -1, t2 = -1;
		for (const auto& o : on_ops) if (o.kind == OpKind::DECODE_WRITE) { if (t1 < 0) t1 = o.time; else if (o.time != t1 && t2 < 0) t2 = o.time; }
		check(t1 == 240'000'000 && t2 == 5'360'000'000, "decode puts land at dispatch + tokens x TPOT: 240 ms and 5,360 ms");
		check(on_t.size() == 4 && on_t[0] == 0 && on_t[1] == 240'000'000 && on_t[2] == 5'360'000'000 && on_t[3] == 10'000'000'000,
			"NextEvent steps arrival, decode, decode, arrival in time order");
		check(off_t.size() == 2, "with decode off the event sequence is the arrivals alone");

		/* Negative control: a single turn with output and NO continuation. The decode puts
		 * still happen (LMCache stores them) but their keys are synthesised and nothing
		 * ever reads them; a lookahead that named them from a non-continuation would show
		 * as read_back > 0 or looked_ahead > 0. */
		const std::string lone = "./.test_decode_lone.jsonl";
		{
			std::ofstream f(lone);
			f << R"({"timestamp":0,"input_length":1000,"output_length":600,"hash_ids":[1,2]})" << "\n";
			f << R"({"timestamp":10000,"input_length":1000,"output_length":10,"hash_ids":[7,8]})" << "\n";
		}
		{
			KvWorkload w;
			auto c = baseConfig(); c.save_decode_cache = true; c.tpot_ns = 10'000'000;
			w.Configure(c, 0, (lba_t)(1ull * kTiB / kSectorBytes));
			w.LoadTrace(lone, TraceFormat::MOONCAKE, ArrivalModel::AS_RECORDED, 4242, 1e-3);
			std::vector<IoOp> o; while (!w.Exhausted() || w.HasPendingDecode()) { o.clear(); w.NextEvent(o); }
			const auto& st = w.GetStats();
			check(st.decode_blocks_written == 2 && st.decode_blocks_synthesised == 2
				&& st.decode_blocks_looked_ahead == 0 && st.decode_blocks_read_back == 0 && st.block_hits == 0,
				"negative control: no continuation -> keys synthesised, written, never read");
		}
	}

	/* ---- 2026-09-09 fixes: three defects found by the audit of 7d8933a ----
	 *
	 * (a) Reset() cleared its own subset of the run state and had missed every tier and
	 *     decode member added on 2026-09-08, so a second run on one object inherited the
	 *     first run's GPU tier and decode queue. Both are cleared in one place now, and
	 *     the assertion is that a Reset() run is identical to a fresh object's -- with a
	 *     GPU tier and decode ON, since those are the members that were missed.
	 * (b) the GPU tier's and the arena wrap's EVICT rows were stamped time 0, which sorts
	 *     the whole tier's evictions before the run in kvops.csv.
	 * (c) the decode lookahead skipped depth 0 (so a request whose decode starts in chunk
	 *     0 could never name the next turn's first chunk) and kept only each
	 *     continuation's FIRST occurrence (so a continuation seen before this request was
	 *     invisible to it). Both showed up only as a synthesised key. */
	{
		const std::string tr = "./.test_fixes.jsonl";
		{
			/* Two sessions sharing a root, and a SHORT prompt (16 tokens = one 512-token
			 * chunk is not even full, so the decode of request 0 starts in chunk 0 and its
			 * lookahead has to come from the root's children). Request 3 re-uses the
			 * continuation first seen at request 1, which is what (c)'s second half needs. */
			std::ofstream f(tr);
			f << R"({"timestamp":0,"input_length":300,"output_length":900,"hash_ids":[1]})" << "\n";
			f << R"({"timestamp":1000,"input_length":900,"output_length":600,"hash_ids":[1,2]})" << "\n";
			f << R"({"timestamp":2000,"input_length":900,"output_length":600,"hash_ids":[1,3]})" << "\n";
			f << R"({"timestamp":3000,"input_length":1500,"output_length":600,"hash_ids":[1,2,4]})" << "\n";
		}
		auto cfg = [&]() {
			auto c = baseConfig();
			c.save_decode_cache = true; c.tpot_ns = 10'000'000;
			c.gpu_tier_bytes = 3ull * 512 * kDsv4BytesPerToken;   //3 chunks: it must evict
			return c;
		};
		auto run = [&](KvWorkload& w, std::vector<KvEvent>& ev) {
			std::vector<IoOp> o;
			while (!w.Exhausted() || w.HasPendingDecode()) { o.clear(); w.NextEvent(o); }
			w.TakeKvEvents(ev);
		};
		KvWorkload w1;
		w1.Configure(cfg(), 0, (lba_t)(1ull * kTiB / kSectorBytes));
		w1.LoadTrace(tr, TraceFormat::MOONCAKE, ArrivalModel::AS_RECORDED, 4242, 1e-3);
		std::vector<KvEvent> ev1; run(w1, ev1);
		const auto s1 = w1.GetStats();

		//(a) the same object again, after Reset()
		w1.Reset();
		std::vector<KvEvent> ev2; run(w1, ev2);
		const auto s2 = w1.GetStats();
		check(s2.block_hits == s1.block_hits && s2.block_writes == s1.block_writes
			&& s2.gpu_tier_hits == s1.gpu_tier_hits && s2.gpu_tier_evictions == s1.gpu_tier_evictions
			&& s2.decode_blocks_written == s1.decode_blocks_written
			&& s2.decode_blocks_looked_ahead == s1.decode_blocks_looked_ahead
			&& ev2.size() == ev1.size(),
			"Reset() clears the tier and decode state: a second run repeats the first exactly");
		check(s1.gpu_tier_evictions > 0, "negative control: the tier really did evict, so Reset had something to clear");

		//(b) no event is stamped before the run, and the stream is in time order
		uint64_t zeros = 0, inversions = 0; time_ns_t prev = 0;
		for (const KvEvent& e : ev1) {
			if (e.time == 0 && e.op == KvOp::EVICT) ++zeros;
			if (e.time < prev) ++inversions;
			prev = e.time;
		}
		check(zeros == 0, "no EVICT row is stamped time 0 with a GPU tier on");
		check(inversions == 0, "the kvops stream is in time order");

		/* (c) six decode chunks: 2 for request 0 (a 300-token prompt, so its decode starts
		 * in chunk 0 and can only be named from the ROOT's children), 1 each for requests 1
		 * and 2, 2 for request 3. Four are named from the trace and request 3's two are
		 * synthesised, because nothing follows it. The old code named only request 1's:
		 * request 0 had no root entry to look in, and request 2's continuation (block 2)
		 * was first seen at request 1, so only its first occurrence was recorded and
		 * request 2 could not see that request 3 uses it again. */
		check(s1.decode_blocks_looked_ahead == 4 && s1.decode_blocks_synthesised == 2,
			"the decode lookahead names the root's children and re-used continuations (4 of 6, 2 have no successor)");
		std::remove(tr.c_str());
	}

	// ---- item 6: the trace-export backend yields a valid schedule ----
	{
		const std::string dev = "./.test_backend.trace", side = "./.test_backend.sidecar.csv";
		{
			TraceExportBackend be(dev, side, 0, 1.0);
			check(be.Ok(), "backend opens its files");
			//Ops arrive out of time order within a 1 ms bound, plus one deallocate.
			const time_ns_t times[] = { 5'000'000, 4'200'000, 6'000'000, 5'500'000, 7'000'000 };
			uint64_t id = 1;
			for (time_ns_t t : times) {
				IoOp o; o.time = t; o.lba = 100 * id; o.sectors = 8; o.type = OpType::WRITE; o.io_id = id++;
				be.Submit(o); be.Release(t - 1'000'000);
			}
			IoOp d; d.time = 7'500'000; d.type = OpType::DEALLOCATE; d.io_id = id++; d.sectors = 8;
			be.Submit(d); be.Release(6'500'000);
			be.Finish();
			const auto& st = be.GetStats();
			check(st.emitted == 5 && st.deallocs_dropped == 1 && st.out_of_order == 0,
				"5 device rows, 1 deallocate kept out of the ASCII file, 0 inversions");
		}
		std::ifstream f(dev); int64_t prev = -1, v; bool sorted = true; int rows = 0;
		std::string line;
		while (std::getline(f, line)) { v = std::stoll(line.substr(0, line.find(' '))); if (v < prev) sorted = false; prev = v; ++rows; }
		check(sorted && rows == 5, "the device file is a non-decreasing schedule");
	}

	/* ---- request-level concurrency, and the closed loop that feeds it ----
	 *
	 * Three assertions, and the third is the one that can fail for a real reason: if
	 * CompleteRead() did nothing, the engine would still admit requests on its own
	 * analytic read time and the test would pass vacuously. Completing every read LATE
	 * must hold slots open and admit strictly FEWER requests in the same window. */
	{
		const uint64_t arena = 64ull * 1024 * 1024 * 1024;
		auto cfgN = [&](uint32_t n, bool sat) {
			KvWorkload::Config c = baseConfig();
			c.max_concurrent_requests = n;
			c.saturate_admission = sat;
			c.prefill_fixed_ns = 11'200'000;
			c.prefill_tokens_per_s = 4780.0;
			c.tpot_ns = 10'200'000;
			return c;
		};

		//1. the bound is respected, and it is not vacuous: N must actually be reached
		{
			KvWorkload w;
			w.Configure(cfgN(4, true), 0, arena);
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			std::vector<IoOp> ops;
			uint32_t peak = 0;
			bool over = false;
			while (w.NextEvent(ops)) {
				peak = std::max(peak, w.InFlight());
				if (w.InFlight() > 4) over = true;
				ops.clear();
			}
			check(!over && peak == 4,
				"concurrency: in flight never exceeds N, and reaches it (peak 4 of 4)");
		}

		//2. NEGATIVE CONTROL: with the feature off nothing is ever resident
		{
			KvWorkload w;
			w.Configure(cfgN(0, false), 0, arena);
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			std::vector<IoOp> ops;
			bool any = false;
			while (w.NextEvent(ops)) { if (w.InFlight()) any = true; ops.clear(); }
			check(!any, "concurrency off: no request is ever tracked as resident");
		}

		//3. THE CLOSED LOOP. A device that answers late must admit fewer requests.
		{
			auto admitted_in = [&](bool slow) {
				/* Compute hold ZEROED on purpose: with the rig's real tpot a slot is held
				 * ~10 s by decode alone and a 500 ms read delay is 5% of it, invisible
				 * inside any short window -- which is how the first version of this test
				 * failed. With the hold at zero, residency is decided by read completion
				 * and nothing else, so this asserts the loop rather than the constants. */
				KvWorkload::Config c = cfgN(4, true);
				c.prefill_fixed_ns = 0;
				c.prefill_tokens_per_s = 0.0;
				c.tpot_ns = 0;
				KvWorkload w;
				w.Configure(c, 0, arena);
				w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
				std::vector<IoOp> ops;
				uint64_t n = 0;
				const time_ns_t window = 5'000'000'000;   //5 s of simulated time
				while (w.NextEvent(ops)) {
					for (const IoOp& o : ops) {
						if (o.type == OpType::READ && slow) {
							//half a second per read: far slower than any analytic model
							w.CompleteRead(o.io_id, o.time + 500'000'000);
						}
					}
					ops.clear();
					if (w.NextEventTime() > window) break;
					n = w.GetStats().requests_replayed;
				}
				return n;
			};
			const uint64_t fast = admitted_in(false);
			const uint64_t slow = admitted_in(true);
			check(slow < fast,
				"closed loop: completing reads LATE admits fewer requests in the same window");
		}

		/* 4. Reset() and the CONCURRENCY state. The 2026-09-09 audit put every run member
		 * in one clearRunState(); the concurrency members added on 2026-09-11 were not put
		 * there, so Reset() left in_flight_ populated, finish_ holding dead entries and
		 * now_ at the end of the previous run. The Reset arm above could not see it: it
		 * runs unbounded, where none of those members is ever touched. */
		{
			KvWorkload w;
			w.Configure(cfgN(4, true), 0, arena);
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			auto run = [&]() {
				std::vector<IoOp> ops;
				uint32_t peak = 0;
				while (w.NextEvent(ops)) { peak = std::max(peak, w.InFlight()); ops.clear(); }
				return std::make_pair(w.GetStats(), peak);
			};
			const auto a = run();
			w.Reset();
			const auto b = run();
			check(a.first.requests_replayed == b.first.requests_replayed
				&& a.first.block_hits == b.first.block_hits
				&& a.first.block_writes == b.first.block_writes
				&& a.second == b.second && w.InFlight() == 0,
				"Reset() clears the concurrency state: a second concurrent run repeats the first");
			//NEGATIVE CONTROL: the arm really did use the members Reset has to clear.
			check(a.second == 4 && a.first.requests_replayed > 0,
				"negative control: the first concurrent run really did fill all 4 slots");
		}
	}

	/* ---- the GPU scheduler, and the loop that makes it worth having ----
	 *
	 * The scalar residency above holds a slot for a term that does not depend on what else
	 * is resident. GpuScheduler runs vLLM's own loop instead -- decode first, chunked
	 * prefill into a token budget, one forward pass per step -- so a request's first token
	 * waits for the passes of every other request in the batch.
	 *
	 * Four assertions, and two of them are the controls. The port itself is gated
	 * separately and at a far finer grain by build/kvgen_sched against the Python it
	 * replaces (900 requests, six arms); what is asserted here is the COUPLING. */
	{
		const uint64_t arena = 64ull * 1024 * 1024 * 1024;
		auto cfgS = [&](uint32_t n, bool closed) {
			KvWorkload::Config c = baseConfig();
			c.max_concurrent_requests = n;
			c.saturate_admission = true;
			c.gpu_sched = true;
			c.closed_loop_reads = closed;
			c.sched.gpu_kv_tokens = 0;
			return c;
		};

		//1. every request reaches a first token, and the passes are not free
		{
			KvWorkload w;
			w.Configure(cfgS(4, false), 0, arena);
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			std::vector<IoOp> ops;
			while (w.NextEvent(ops)) ops.clear();
			uint64_t with_ttft = 0, positive = 0;
			for (uint64_t i = 0; i < w.GetStats().requests_replayed; ++i) {
				if (!w.SchedHasTtft(i)) continue;
				with_ttft++;
				if (w.SchedTtftMs(i) > 0.0) positive++;
			}
			check(with_ttft > 0 && with_ttft == positive && w.SchedPasses() > 0,
				"gpu scheduler: every request that ran reports a positive TTFT");
		}

		//2. batching COSTS TTFT: the same trace at width 8 is slower per request than at 1
		{
			auto medianTtft = [&](uint32_t n) {
				KvWorkload w;
				w.Configure(cfgS(n, false), 0, arena);
				w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
				std::vector<IoOp> ops;
				while (w.NextEvent(ops)) ops.clear();
				std::vector<double> v;
				for (uint64_t i = 0; i < w.GetStats().requests_replayed; ++i) {
					if (w.SchedHasTtft(i)) v.push_back(w.SchedTtftMs(i));
				}
				std::sort(v.begin(), v.end());
				return v.empty() ? 0.0 : v[v.size() / 2];
			};
			const double one = medianTtft(1), eight = medianTtft(8);
			check(one > 0.0 && eight > one,
				"gpu scheduler: a request waits behind the batch, so width 8 costs more TTFT than 1");
		}

		/* 3. THE CLOSED LOOP, and this is the assertion the whole port exists for: a
		 * restore the DEVICE completes late must push that request's first token out. The
		 * open-loop arm cannot produce this at all -- there is nowhere for a device time
		 * to enter it. */
		{
			auto medianTtft = [&](time_ns_t read_delay) {
				KvWorkload w;
				w.Configure(cfgS(4, true), 0, arena);
				w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
				std::vector<IoOp> ops;
				while (w.NextEvent(ops)) {
					for (const IoOp& o : ops) {
						if (o.type == OpType::READ) w.CompleteRead(o.io_id, o.time + read_delay);
					}
					ops.clear();
				}
				std::vector<double> v;
				for (uint64_t i = 0; i < w.GetStats().requests_replayed; ++i) {
					if (w.SchedHasTtft(i)) v.push_back(w.SchedTtftMs(i));
				}
				std::sort(v.begin(), v.end());
				return v.empty() ? 0.0 : v[v.size() / 2];
			};
			const double quick = medianTtft(1'000'000);        //1 ms per read
			const double slow  = medianTtft(500'000'000);      //500 ms per read
			check(quick > 0.0 && slow > quick,
				"closed loop: a device that completes restores late pushes TTFT out");
		}

		/* 4. NEGATIVE CONTROL for the loop. With closed_loop_reads set and NOBODY calling
		 * CompleteRead, the engine must STALL rather than quietly fall back to its own
		 * analytic read time. A closed loop that re-opens itself when unattended is
		 * indistinguishable from one that works, which is the failure worth catching.
		 *
		 * Requests that MISS complete without the device -- there is nothing to wait for
		 * -- so the stall lands at the first request that restores: the loop ends early,
		 * with requests resident, with fewer first tokens than requests sent. */
		{
			KvWorkload w;
			w.Configure(cfgS(4, true), 0, arena);
			w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
			std::vector<IoOp> ops;
			uint64_t events = 0, reads = 0;
			while (w.NextEvent(ops) && events < 100000) {
				for (const IoOp& o : ops) if (o.type == OpType::READ) reads++;
				ops.clear(); events++;
			}
			uint64_t with_ttft = 0;
			for (uint64_t i = 0; i < w.GetStats().requests_replayed; ++i) {
				if (w.SchedHasTtft(i)) with_ttft++;
			}
			check(events < 100000 && reads > 0 && w.InFlight() > 0
				&& with_ttft < w.GetStats().requests_replayed,
				"negative control: closed loop with no CompleteRead stalls at the first restore, it does not fall back");
		}

		/* 5. THE LOAD IS IN THE PASS, so it is in every co-resident request's step. vLLM
		 * runs start_load_kv() on the engine thread before the forward pass, and LMCache's
		 * connector retrieves there synchronously: a restore the device completes late
		 * lengthens the inter-token gap of every request decoding in that pass, not only
		 * the first token of the request that asked. The control is width 1, where no one
		 * is co-resident: the same device delay moves TTFT and leaves the decode steps
		 * exactly where they were. */
		{
			auto meanStep = [&](uint32_t n, time_ns_t read_delay) {
				KvWorkload w;
				w.Configure(cfgS(n, true), 0, arena);
				w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
				std::vector<IoOp> ops;
				while (w.NextEvent(ops)) {
					for (const IoOp& o : ops) {
						if (o.type == OpType::READ) w.CompleteRead(o.io_id, o.time + read_delay);
					}
					ops.clear();
				}
				double sum = 0.0; uint64_t cnt = 0;
				for (uint64_t i = 0; i < w.GetStats().requests_replayed; ++i) {
					const std::vector<double>* v = w.SchedStepsMs(i);
					if (!v) continue;
					for (double x : *v) { sum += x; cnt++; }
				}
				return cnt ? sum / (double)cnt : 0.0;
			};
			const double w4_quick = meanStep(4, 1'000'000), w4_slow = meanStep(4, 500'000'000);
			const double w1_quick = meanStep(1, 1'000'000), w1_slow = meanStep(1, 500'000'000);
			/* 12k restores, each stalling the ~3 other residents for the extra 499 ms, over
			 * 4.1M decode steps: about +4 ms on a 28 ms mean. Charged to nobody, it is +0. */
			check(w4_quick > 0.0 && w4_slow > w4_quick + 2.0,
				"in-pass load: a slow device lengthens co-resident requests' decode steps at width 4");
			check(w1_quick > 0.0 && w1_slow == w1_quick,
				"control: at width 1 nobody is co-resident, and the same delay leaves the decode steps untouched");
		}

		/* 6. PREEMPTION. vLLM counts KV in blocks and, when a running request cannot get
		 * its next block, evicts the youngest running request to the front of the waiting
		 * queue (scheduler.py:678). With a KV budget that four conv requests cannot share,
		 * the scheduler must preempt -- and every request must still emit every token,
		 * with the evicted ones coming back through the device (a re-load). The control is
		 * the same run with the cap off: zero preemptions, same token counts. */
		{
			auto runCap = [&](uint64_t kv_tokens, uint64_t& pre, uint64_t& steps_total,
					uint64_t& reads, uint64_t& with_ttft) {
				KvWorkload::Config c = cfgS(4, true);
				c.sched.gpu_kv_tokens = kv_tokens;
				KvWorkload w;
				w.Configure(c, 0, arena);
				w.LoadTrace(conv, TraceFormat::AUTO, ArrivalModel::AS_RECORDED, 1, 1e-3);
				std::vector<IoOp> ops;
				reads = 0;
				while (w.NextEvent(ops)) {
					for (const IoOp& o : ops) {
						if (o.type == OpType::READ) { reads++; w.CompleteRead(o.io_id, o.time + 1'000'000); }
					}
					ops.clear();
				}
				pre = w.SchedPreemptions();
				steps_total = 0; with_ttft = 0;
				for (uint64_t i = 0; i < w.GetStats().requests_replayed; ++i) {
					const std::vector<double>* v = w.SchedStepsMs(i);
					if (v) steps_total += v->size();
					if (w.SchedHasTtft(i)) with_ttft++;
				}
				return w.GetStats().requests_replayed;
			};
			uint64_t pre_cap, steps_cap, reads_cap, ttft_cap, pre_off, steps_off, reads_off, ttft_off;
			const uint64_t n_cap = runCap(16384, pre_cap, steps_cap, reads_cap, ttft_cap);
			const uint64_t n_off = runCap(0, pre_off, steps_off, reads_off, ttft_off);
			check(pre_cap > 0 && n_cap == n_off && ttft_cap == n_cap && steps_cap == steps_off,
				"preemption: a KV budget four requests cannot share evicts running requests, and every token still comes out");
			check(reads_cap > reads_off,
				"preemption: an evicted request comes back through the device (more restore reads than with the cap off)");
			check(pre_off == 0 && ttft_off == n_off,
				"control: with the cap off nothing is preempted");
		}
	}

	printf("\n%s (%d failures)\n", fails ? "FAILURES" : "ALL PASS", fails);
	return fails ? 1 : 0;
}
